// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The thumbnail body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 4) and the cache behind it.
//
// Every fixture is written into the test's own temporary folder: the recording is a few bytes because the body reads no
// packet of it (the producers are injected), the pictures are a real PNG header plus padding so a cache hit finds the
// size it must answer, and the cache folder is a directory this test owns. The two rows that drive the product's own
// picture code - the WIC encoder and the keyframe decode over a Matroska file with a JPEG frame in it - generate their
// inputs the same way, so nothing is checked in.
//
// What each row pins, and the revert it catches:
//   - AnswersTheShellPictureAndCachesIt: the shell answers, the reply is the picture's own size and a `png` type, and
//   the
//     second request for the same file and box is answered without the shell. Catches a body with no cache, a key that
//     misses its own entry, and a reply whose strings are in the other order.
//   - FallsBackToTheKeyframeWhenTheShellHasNone: the shell answers nothing and the decode does, with a `jpeg` type.
//     Catches a body that refuses instead of falling back and one that swaps the encodings.
//   - RefusesWhenNeitherProducerAnswers: both answer nothing, so the answer is a refusal with a sentence. Catches an
//     empty success and catches a status of Internal, which the route would report as this process's failure.
//   - ClampsTheBoxToTheAllowedWidths: 1000x1000 is asked as 640x1000 - the widest tile that does not exceed the
//   request,
//     and a height capped by what a page may ask for - and 50x50 as 96x96. Catches a body that passes the page's number
//     to the shell and the decoder unchanged.
//   - RebuildsWhenTheFileChanged: the same path written again with other bytes answers a second build. Catches a key
//     without the file's identity, size or time.
//   - FindsThePictureASecondSessionBuilt: a new body over the same folder answers the entry the first one wrote.
//     Catches an in-memory cache and a name that is not a function of the key.
//   - RefusesWhenTheCacheFolderCannotBeCreated: a folder below a file, so the cache cannot exist. Catches an exception,
//   a
//     crash and a silent success, and pins that the status is Internal - the tray's own answer for a broken process.
//   - RebuildsACachedFileThePersonDeleted: the entry is removed between two requests and the second is answered by a
//   new
//     build. Catches a hit that refuses when the file it names has gone.
//   - RebuildsACachedFileThatIsNotAPicture: the entry is overwritten with text, so the header read fails and the
//   picture
//     is built again. Catches a hit that trusts the file's name.
//   - EvictsTheOldestPictureAndKeepsTheOneItAnswered: two files and a cap of one picture, so the first entry goes and
//   the
//     second stays. Catches a cache that never sweeps and a sweep that removes the file the answer names.
//   - RefusesAPathOutsideTheRootsARecordingMissingAFolder: the admission this body shares with the file operations.
//   - RefusesARequestWithoutItsThreeFields: the shape, with the request id and the op kept in the refusal.
//   - WritesNoPathInAnyLineAndFoldsRepeatedRefusals: the log contract - the build line carries the size and the source
//     and never a path, and a repeated refusal is folded with the injected clock.
//   - ReadsTheSizeOfThePicturesThisBuildWrites: the WIC encoder writes PNG and JPEG and the header reader answers both
//     sizes, so the two halves of a cache hit are tested against each other rather than against a golden file.
//   - DecodesAKeyframeFromAPictureInAContainer: the real decoder path, over a Matroska file carrying one JPEG frame.
//     Catches a fallback that never opens the file, one that answers the source size instead of the box, and one that
//     forgets to force the alpha byte.
#include "frontend/agent/agent_thumbnail.h"
#include "frontend/agent/agent_codec_log.h"
#include "tests/hang_limit.h"
#include "tests/running_test_folder.h"

#include <gtest/gtest.h>

#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>
}

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::AgentThumbnail;
using ce::frontend::agent::AgentThumbnailOptions;
using ce::frontend::agent::DecodeKeyframe;
using ce::frontend::agent::EncodeAgentFrame;
using ce::frontend::agent::EncodeImage;
using ce::frontend::agent::kThumbnailWidths;
using ce::frontend::agent::ReadImageSize;
using ce::frontend::agent::ThumbnailImage;
using ce::frontend::agent::WideToUtf8;

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    WideToUtf8(path.wstring(), text);
    return text;
}

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

std::string ReadBytes(const std::filesystem::path& path, size_t limit) {
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    std::string bytes(limit, '\0');
    DWORD received = 0;
    const BOOL ok = ::ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &received, nullptr);
    CloseHandle(handle);
    if (ok == FALSE)
        return {};
    bytes.resize(received);
    return bytes;
}

// A PNG header of exactly `width` x `height` and `total` bytes: the eight-byte signature, an IHDR chunk with the two
// dimensions big-endian, and padding where the compressed data would be. The header reader only looks at the first 24
// bytes and the size on disk is what a cache hit answers, so a synthetic picture is enough for every row that does not
// decode one.
std::string FakePng(uint32_t width, uint32_t height, size_t total) {
    // The signature and the IHDR chunk, appended with explicit lengths: a literal that carries a NUL ends a
    // strlen-based append at that byte, which would leave the header one chunk short of a picture.
    std::string bytes("\x89PNG\r\n\x1a\n", 8);
    bytes.append(std::string("\x00\x00\x00\x0dIHDR", 8));
    const auto append_be32 = [&bytes](uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
    };
    append_be32(width);
    append_be32(height);
    bytes.push_back('\x08');
    bytes.push_back('\x06');
    bytes.append(std::string("\x00\x00\x00", 3));
    if (bytes.size() < total)
        bytes.resize(total, '\x5a');
    return bytes;
}

AgentFrame Request(const std::filesystem::path& path, int64_t width, int64_t height, int64_t mtime = 0) {
    AgentFrame frame;
    frame.request_id = 41;
    frame.op = AgentOp::Thumbnail;
    frame.status = AgentStatus::Ok;
    frame.fields = {width, height, mtime};
    frame.strings = {Wire(path)};
    return frame;
}

// The reply must be a frame the agent can actually send: a body whose strings or counts came out wrong is caught here
// rather than on the pipe.
void ExpectOk(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    ASSERT_EQ(reply.fields.size(), 3u);
    ASSERT_EQ(reply.strings.size(), 2u);
    EXPECT_GT(reply.fields[0], 0);
    EXPECT_GT(reply.fields[1], 0);
    EXPECT_GT(reply.fields[2], 0);
    EXPECT_FALSE(reply.strings[0].empty());
    EXPECT_TRUE(reply.strings[1] == "png" || reply.strings[1] == "jpeg") << reply.strings[1];
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

void ExpectRefused(const AgentFrame& reply, AgentStatus status, std::string_view sentence_part = {}) {
    EXPECT_EQ(reply.status, status);
    ASSERT_EQ(reply.strings.size(), 1u);
    ASSERT_TRUE(reply.fields.empty());
    EXPECT_FALSE(reply.strings[0].empty());
    if (!sentence_part.empty())
        EXPECT_NE(reply.strings[0].find(sentence_part), std::string::npos) << reply.strings[0];
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

// What the injected producers did, so a row can pin both the answer and the work behind it.
struct Scripted {
    int shell_calls = 0;
    int decode_calls = 0;
    int encode_calls = 0;
    uint32_t last_box_width = 0;
    uint32_t last_box_height = 0;
    uint32_t shell_width = 320;
    uint32_t shell_height = 180;
    uint32_t decode_width = 640;
    uint32_t decode_height = 360;
    uint8_t shell_fill = 0x40;  // every byte of the shell's picture, its alpha included
    bool shell_answers = true;
    bool decode_answers = true;
    uint64_t picture_bytes = 96;
};

AgentThumbnailOptions OptionsOf(const AgentRoots& roots, const std::filesystem::path& cache_root, Scripted& scripted) {
    AgentThumbnailOptions options;
    options.roots = roots;
    options.cache_root = cache_root.wstring();
    options.answer_wait = ce::test_support::kHangLimit;
    options.shell = [&scripted](const std::wstring&, uint32_t width, uint32_t height, ThumbnailImage& out,
                                std::string& why) {
        ++scripted.shell_calls;
        scripted.last_box_width = width;
        scripted.last_box_height = height;
        if (!scripted.shell_answers) {
            why = "scripted: no shell thumbnail";
            return false;
        }
        out.width = scripted.shell_width;
        out.height = scripted.shell_height;
        out.pixels.assign(static_cast<size_t>(out.width) * out.height * 4, scripted.shell_fill);
        return true;
    };
    options.decode = [&scripted](const std::wstring&, uint32_t width, uint32_t height, ThumbnailImage& out,
                                 std::string& why) {
        ++scripted.decode_calls;
        if (scripted.last_box_width == 0)
            scripted.last_box_width = width;
        if (scripted.last_box_height == 0)
            scripted.last_box_height = height;
        if (!scripted.decode_answers) {
            why = "scripted: no frame";
            return false;
        }
        out.width = scripted.decode_width;
        out.height = scripted.decode_height;
        out.pixels.assign(static_cast<size_t>(out.width) * out.height * 4, 0x7f);
        return true;
    };
    options.encode = [&scripted](const ThumbnailImage& image, bool, const std::wstring& path, uint64_t& bytes,
                                 std::string& why) {
        ++scripted.encode_calls;
        const std::string written = FakePng(image.width, image.height, (std::max)(scripted.picture_bytes, size_t{24}));
        const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            why = "scripted: the cache file could not be written";
            return false;
        }
        DWORD written_bytes = 0;
        const BOOL ok =
            ::WriteFile(handle, written.data(), static_cast<DWORD>(written.size()), &written_bytes, nullptr);
        CloseHandle(handle);
        if (ok == FALSE || written_bytes != written.size()) {
            why = "scripted: the cache file could not be written";
            return false;
        }
        bytes = written.size();
        return true;
    };
    return options;
}

class AgentThumbnailTest : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = ce::test_support::RunningTestFolder("agent_thumbnail");
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        out_ = base_ / "out";
        outside_ = base_ / "outside";
        cache_ = base_ / "cache";
        for (const std::filesystem::path& folder : {out_, outside_, out_ / "sub"})
            ASSERT_TRUE(std::filesystem::create_directories(folder));
        ASSERT_TRUE(WriteBytes(out_ / "clip.mp4", "not a container, and never read as one"));
        ASSERT_TRUE(WriteBytes(out_ / "second.mp4", "another recording"));
        ASSERT_TRUE(WriteBytes(outside_ / "secret.mp4", "outside the roots"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        ASSERT_TRUE(roots_.Add(out_.wstring(), refusal)) << AgentPathRefusalName(refusal);
        // The product's encoder creates a WIC factory and the shell's provider is a COM server: both need an apartment,
        // which the agent's session initializes on its own thread and this fixture does for the test's.
        ASSERT_TRUE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)));
    }

    void TearDown() override {
        CoUninitialize();
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    size_t EntriesIn(const std::filesystem::path& folder) const {
        size_t count = 0;
        std::error_code ignored;
        for (const auto& entry : std::filesystem::directory_iterator(folder, ignored))
            count += entry.is_directory(ignored) ? 0 : 1;
        return count;
    }

    std::filesystem::path base_;
    std::filesystem::path out_;
    std::filesystem::path outside_;
    std::filesystem::path cache_;
    AgentRoots roots_;
};

TEST_F(AgentThumbnailTest, AnswersTheShellPictureAndCachesIt) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    AgentFrame reply = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], 320);
    EXPECT_EQ(reply.fields[1], 180);
    EXPECT_EQ(reply.fields[2], static_cast<int64_t>(scripted.picture_bytes));
    EXPECT_EQ(reply.strings[1], "png");
    EXPECT_EQ(scripted.shell_calls, 1);
    EXPECT_EQ(scripted.decode_calls, 0);
    // The answer names a file inside the cache, and the file is there with the size the reply claims.
    std::wstring wide;
    ASSERT_TRUE(ce::frontend::agent::Utf8ToWide(reply.strings[0], wide));
    const std::filesystem::path picture(wide);
    EXPECT_EQ(picture.parent_path(), cache_);
    EXPECT_EQ(ReadBytes(picture, 4096).size(), scripted.picture_bytes);
    // The same file and box again: answered from the cache, with the same size and no second shell call.
    const AgentFrame again = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(again);
    EXPECT_EQ(again.strings[0], reply.strings[0]);
    EXPECT_EQ(again.fields[2], reply.fields[2]);
    EXPECT_EQ(scripted.shell_calls, 1);
    EXPECT_EQ(scripted.encode_calls, 1);
}

TEST_F(AgentThumbnailTest, FallsBackToTheKeyframeWhenTheShellHasNone) {
    Scripted scripted;
    scripted.shell_answers = false;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    const AgentFrame reply = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    // The scripted frame is 640x360; what is stored fits the box that was asked for.
    EXPECT_EQ(reply.fields[0], 320);
    EXPECT_EQ(reply.fields[1], 180);
    EXPECT_EQ(reply.strings[1], "jpeg");
    EXPECT_EQ(scripted.shell_calls, 1);
    EXPECT_EQ(scripted.decode_calls, 1);
}

TEST_F(AgentThumbnailTest, RefusesWhenNeitherProducerAnswers) {
    Scripted scripted;
    scripted.shell_answers = false;
    scripted.decode_answers = false;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    ExpectRefused(options.Thumbnail(Request(out_ / "clip.mp4", 320, 0)), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.encode_calls, 0);
}

TEST_F(AgentThumbnailTest, DoesNotTryAFileWithoutAPictureAgainUntilItChangesOrTheTimeIsUp) {
    // Revert: every redraw of the grid sent the same file through the shell and the decoder again.
    Scripted scripted;
    scripted.shell_answers = false;
    scripted.decode_answers = false;
    int64_t clock = 1000;
    AgentThumbnailOptions options = OptionsOf(roots_, cache_, scripted);
    options.now_ms = [&clock]() { return clock; };
    AgentThumbnail body(std::move(options));
    ExpectRefused(body.Thumbnail(Request(out_ / "clip.mp4", 320, 0)), AgentStatus::Refused, "no picture");
    ExpectRefused(body.Thumbnail(Request(out_ / "clip.mp4", 320, 0)), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.shell_calls, 1);
    EXPECT_EQ(scripted.decode_calls, 1);
    // Another file is not affected.
    ExpectRefused(body.Thumbnail(Request(out_ / "second.mp4", 320, 0)), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.shell_calls, 2);
    // Somebody pressed Refresh. Revert: it changed nothing for ten minutes.
    AgentFrame again = Request(out_ / "clip.mp4", 320, 0);
    again.fields.push_back(0);
    ExpectRefused(body.Thumbnail(again), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.shell_calls, 2);
    again.fields.back() = 1;
    ExpectRefused(body.Thumbnail(again), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.shell_calls, 3);
    scripted.shell_calls = 2;
    // The file changed: it is another recording and is tried at once.
    scripted.shell_answers = true;
    ASSERT_TRUE(WriteBytes(out_ / "clip.mp4", "a longer recording, written again over the same name"));
    ExpectOk(body.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    EXPECT_EQ(scripted.shell_calls, 3);
    // The time is up: the other file gets another chance.
    ExpectRefused(body.Thumbnail(Request(out_ / "second.mp4", 320, 0)), AgentStatus::Refused, "no picture");
    EXPECT_EQ(scripted.shell_calls, 3);
    clock += ce::frontend::agent::kNoPictureRetryMs;
    ExpectOk(body.Thumbnail(Request(out_ / "second.mp4", 320, 0)));
    EXPECT_EQ(scripted.shell_calls, 4);
}

TEST_F(AgentThumbnailTest, StoresTheShellsPictureAtTheBoxsSizeAndAsJpegUnlessItIsTransparent) {
    // The shell answers the size it has, whatever was asked for. Revert: 1280x720 PNGs of up to 2 MB each were stored
    // for a 320x180 tile, and one over 2 MB was refused on every request.
    Scripted scripted;
    scripted.shell_width = 1280;
    scripted.shell_height = 720;
    scripted.shell_fill = 0xFF;
    AgentThumbnail body(OptionsOf(roots_, cache_, scripted));
    const AgentFrame opaque = body.Thumbnail(Request(out_ / "clip.mp4", 960, 540));
    ExpectOk(opaque);
    EXPECT_EQ(opaque.fields[0], 960);
    EXPECT_EQ(opaque.fields[1], 540);
    EXPECT_EQ(opaque.strings[1], "jpeg");
    // A provider that writes no alpha at all is opaque too; only a picture with holes in it needs PNG.
    scripted.shell_fill = 0;
    ASSERT_TRUE(WriteBytes(out_ / "no-alpha.mp4", "a third recording"));
    EXPECT_EQ(body.Thumbnail(Request(out_ / "no-alpha.mp4", 960, 540)).strings.back(), "jpeg");
    scripted.shell_fill = 0x40;
    const AgentFrame translucent = body.Thumbnail(Request(out_ / "second.mp4", 960, 540));
    ExpectOk(translucent);
    EXPECT_EQ(translucent.fields[0], 960);
    EXPECT_EQ(translucent.strings[1], "png");
}

TEST_F(AgentThumbnailTest, RemovesThePicturesOfAnEarlierBuildAndNothingElse) {
    ASSERT_TRUE(std::filesystem::create_directories(cache_));
    const std::filesystem::path old_png = cache_ / "1a2b3c4d_0001000000000abc_00000000000f4240_0000019b0f2e3d4c_320x180.png";
    const std::filesystem::path old_jpeg =
        cache_ / "1a2b3c4d_0001000000000abc_00000000000f4240_0000019b0f2e3d4c_640x360.jpeg";
    const std::filesystem::path foreign = cache_ / "holiday_320x180.png";
    for (const std::filesystem::path& path : {old_png, old_jpeg, foreign})
        ASSERT_TRUE(WriteBytes(path, "bytes"));
    Scripted scripted;
    AgentThumbnail body(OptionsOf(roots_, cache_, scripted));
    const AgentFrame reply = body.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    EXPECT_FALSE(std::filesystem::exists(old_png));
    EXPECT_FALSE(std::filesystem::exists(old_jpeg));
    EXPECT_TRUE(std::filesystem::exists(foreign));
    // This build's own entry is not one of them, now or for the next session.
    AgentThumbnail next(OptionsOf(roots_, cache_, scripted));
    ExpectOk(next.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    EXPECT_EQ(scripted.shell_calls, 1);
}

TEST_F(AgentThumbnailTest, ScalingKeepsTheAspectAveragesAndNeverEnlarges) {
    // Black and white columns, one pixel each: a scaler that picks a pixel answers black or white, one that averages
    // answers grey.
    ThumbnailImage image;
    image.width = 64;
    image.height = 32;
    for (uint32_t index = 0; index < image.width * image.height; ++index) {
        const uint8_t value = index % 2 == 0 ? 0 : 0xFF;
        image.pixels.insert(image.pixels.end(), {value, value, value, 0xFF});
    }
    std::string why;
    ThumbnailImage kept = image;
    ASSERT_TRUE(ce::frontend::agent::FitImageIntoBox(kept, 640, 360, why)) << why;
    EXPECT_EQ(kept.width, 64u);
    EXPECT_EQ(kept.pixels, image.pixels);
    ASSERT_TRUE(ce::frontend::agent::FitImageIntoBox(image, 16, 16, why)) << why;
    EXPECT_EQ(image.width, 16u);
    EXPECT_EQ(image.height, 8u);
    ASSERT_TRUE(image.valid());
    for (size_t index = 0; index < image.pixels.size(); index += 4) {
        EXPECT_NEAR(image.pixels[index], 0x80, 24) << index;
        EXPECT_EQ(image.pixels[index + 3], 0xFF) << index;
    }
}

TEST_F(AgentThumbnailTest, ClampsTheBoxToTheAllowedWidths) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    // 1000 is answered at the widest tile that does not exceed it, and a height of 1000 is capped at twice that width.
    ExpectOk(options.Thumbnail(Request(out_ / "clip.mp4", 1000, 1000)));
    EXPECT_EQ(scripted.last_box_width, 960u);
    EXPECT_EQ(scripted.last_box_height, 1000u);
    // What the page asks for an opened recording, on a 1080p, a 1440p and a 4K screen.
    for (const uint32_t width : {1920u, 2560u, 3840u}) {
        ExpectOk(options.Thumbnail(Request(out_ / "clip.mp4", width, width * 9 / 16)));
        EXPECT_EQ(scripted.last_box_width, width);
        EXPECT_EQ(scripted.last_box_height, width * 9 / 16);
    }
    scripted.last_box_width = 0;
    scripted.last_box_height = 0;
    // Below the smallest tile the smallest width is used, so a page cannot ask for a picture the cache has no entry for
    // outside the set; the height it asked for is honoured, because it is the box the tile has room for.
    ExpectOk(options.Thumbnail(Request(out_ / "second.mp4", 50, 50)));
    EXPECT_EQ(scripted.last_box_width, kThumbnailWidths[0]);
    EXPECT_EQ(scripted.last_box_height, 50u);
    // A height of 0 is a square box of the width's own size.
    scripted.last_box_width = 0;
    scripted.last_box_height = 0;
    ExpectOk(options.Thumbnail(Request(out_ / "clip.mp4", 160, 0)));
    EXPECT_EQ(scripted.last_box_width, 160u);
    EXPECT_EQ(scripted.last_box_height, 160u);
}

TEST_F(AgentThumbnailTest, RebuildsWhenTheFileChanged) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    ExpectOk(options.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    EXPECT_EQ(scripted.shell_calls, 1);
    // The same name with other bytes: a re-recorded clip. Another size and another write time, so every part of the key
    // that a re-record changes has changed.
    ASSERT_TRUE(WriteBytes(out_ / "clip.mp4", "a longer recording, written again over the same name"));
    ExpectOk(options.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    EXPECT_EQ(scripted.shell_calls, 2);
    EXPECT_EQ(EntriesIn(cache_), 2u);
}

TEST_F(AgentThumbnailTest, FindsThePictureASecondSessionBuilt) {
    Scripted scripted;
    {
        AgentThumbnail first(OptionsOf(roots_, cache_, scripted));
        ExpectOk(first.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    }
    EXPECT_EQ(scripted.shell_calls, 1);
    // A second body over the same folder - the next tray session - answers without the shell at all, which is what
    // makes the folder worth keeping between sessions.
    scripted.shell_answers = false;
    AgentThumbnail second(OptionsOf(roots_, cache_, scripted));
    const AgentFrame reply = second.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], 320);
    EXPECT_EQ(scripted.shell_calls, 1);
    EXPECT_EQ(scripted.decode_calls, 0);
}

TEST_F(AgentThumbnailTest, RefusesWhenTheCacheFolderCannotBeCreated) {
    Scripted scripted;
    // A folder below a file can never be created, which is the state a volume with no room or another account's profile
    // leaves this body in.
    AgentThumbnail options(OptionsOf(roots_, (out_ / "clip.mp4" / "thumbs"), scripted));
    ExpectRefused(options.Thumbnail(Request(out_ / "clip.mp4", 320, 0)), AgentStatus::Internal, "cache folder");
    EXPECT_EQ(scripted.shell_calls, 0);
}

TEST_F(AgentThumbnailTest, RebuildsACachedFileThePersonDeleted) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    const AgentFrame reply = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    std::wstring wide;
    ASSERT_TRUE(ce::frontend::agent::Utf8ToWide(reply.strings[0], wide));
    ASSERT_TRUE(DeleteFileW(std::wstring(wide).c_str()) != FALSE);
    EXPECT_EQ(scripted.shell_calls, 1);
    const AgentFrame rebuilt = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(rebuilt);
    EXPECT_EQ(scripted.shell_calls, 2);
}

TEST_F(AgentThumbnailTest, RebuildsACachedFileThatIsNotAPicture) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    const AgentFrame reply = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(reply);
    std::wstring wide;
    ASSERT_TRUE(ce::frontend::agent::Utf8ToWide(reply.strings[0], wide));
    ASSERT_TRUE(WriteBytes(std::filesystem::path(wide), "this is not a picture"));
    const AgentFrame rebuilt = options.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(rebuilt);
    EXPECT_EQ(scripted.shell_calls, 2);
    EXPECT_EQ(scripted.encode_calls, 2);
}

TEST_F(AgentThumbnailTest, EvictsTheOldestPictureAndKeepsTheOneItAnswered) {
    Scripted scripted;
    AgentThumbnailOptions options = OptionsOf(roots_, cache_, scripted);
    // One picture's worth of room: the second build has to make space, and the entry it just answered must survive.
    options.cache_bytes = scripted.picture_bytes;
    AgentThumbnail body(std::move(options));
    const AgentFrame first = body.Thumbnail(Request(out_ / "clip.mp4", 320, 0));
    ExpectOk(first);
    EXPECT_EQ(EntriesIn(cache_), 1u);
    const AgentFrame second = body.Thumbnail(Request(out_ / "second.mp4", 320, 0));
    ExpectOk(second);
    EXPECT_EQ(EntriesIn(cache_), 1u);
    std::wstring kept;
    ASSERT_TRUE(ce::frontend::agent::Utf8ToWide(second.strings[0], kept));
    EXPECT_FALSE(ReadBytes(std::filesystem::path(kept), 4096).empty());
    std::wstring evicted;
    ASSERT_TRUE(ce::frontend::agent::Utf8ToWide(first.strings[0], evicted));
    EXPECT_TRUE(ReadBytes(std::filesystem::path(evicted), 4096).empty());
}

TEST_F(AgentThumbnailTest, RefusesAPathOutsideTheRootsARecordingMissingAFolder) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    ExpectRefused(options.Thumbnail(Request(outside_ / "secret.mp4", 320, 0)), AgentStatus::Refused, "folder");
    ExpectRefused(options.Thumbnail(Request(out_ / "sub", 320, 0)), AgentStatus::Refused, "folder");
    ExpectRefused(options.Thumbnail(Request(out_ / "missing.mp4", 320, 0)), AgentStatus::Refused,
                  "could not be opened");
    EXPECT_EQ(scripted.shell_calls, 0);
}

TEST_F(AgentThumbnailTest, RefusesARequestWithoutItsThreeFields) {
    Scripted scripted;
    AgentThumbnail options(OptionsOf(roots_, cache_, scripted));
    AgentFrame request = Request(out_ / "clip.mp4", 320, 0);
    request.fields.resize(2);
    const AgentFrame reply = options.Thumbnail(request);
    ExpectRefused(reply, AgentStatus::Refused, "did not carry");
    EXPECT_EQ(reply.request_id, request.request_id);
    EXPECT_EQ(reply.op, AgentOp::Thumbnail);
    EXPECT_EQ(scripted.shell_calls, 0);
}

TEST_F(AgentThumbnailTest, WritesNoPathInAnyLineAndFoldsRepeatedRefusals) {
    Scripted scripted;
    std::vector<std::pair<int32_t, std::string>> lines;
    int64_t clock = 1000;
    AgentThumbnailOptions options = OptionsOf(roots_, cache_, scripted);
    options.log = [&lines](int32_t level, const std::string& line) { lines.emplace_back(level, line); };
    options.now_ms = [&clock]() { return clock; };
    AgentThumbnail body(std::move(options));
    ExpectOk(body.Thumbnail(Request(out_ / "clip.mp4", 320, 0)));
    ASSERT_FALSE(lines.empty());
    EXPECT_NE(lines.back().second.find("thumbnail ok: 320x180 png"), std::string::npos) << lines.back().second;
    EXPECT_EQ(lines.back().second.find(Wire(out_)), std::string::npos) << lines.back().second;
    // The same refusal twice inside the gate's minute is one line; a second minute is a second line.
    ExpectRefused(body.Thumbnail(Request(out_ / "missing.mp4", 320, 0)), AgentStatus::Refused);
    const size_t after_first = lines.size();
    ExpectRefused(body.Thumbnail(Request(out_ / "missing.mp4", 320, 0)), AgentStatus::Refused);
    EXPECT_EQ(lines.size(), after_first);
    clock += 60001;
    ExpectRefused(body.Thumbnail(Request(out_ / "missing.mp4", 320, 0)), AgentStatus::Refused);
    EXPECT_EQ(lines.size(), after_first + 1);
    for (const auto& line : lines)
        EXPECT_EQ(line.second.find(Wire(out_)), std::string::npos) << line.second;
}

TEST_F(AgentThumbnailTest, ReadsTheSizeOfThePicturesThisBuildWrites) {
    // The real encoder, over a picture built here: PNG keeps the transparency and JPEG is the smaller one a decoded
    // frame becomes, which is the choice the body makes and this row pins at the file level.
    ThumbnailImage image;
    image.width = 64;
    image.height = 36;
    image.pixels.assign(static_cast<size_t>(image.width) * image.height * 4, 0x30);
    for (size_t index = 3; index < image.pixels.size(); index += 4)
        image.pixels[index] = 0xFF;
    for (const bool png : {true, false}) {
        const std::filesystem::path path = base_ / (png ? "picture.png" : "picture.jpeg");
        uint64_t bytes = 0;
        std::string why;
        ASSERT_TRUE(EncodeImage(image, png, path.wstring(), bytes, why)) << why;
        EXPECT_GT(bytes, 24u);
        EXPECT_LE(bytes, ce::frontend::agent::kMaxThumbnailImageBytes);
        uint32_t width = 0;
        uint32_t height = 0;
        ASSERT_TRUE(ReadImageSize(ReadBytes(path, 65536), width, height)) << path;
        EXPECT_EQ(width, 64u);
        EXPECT_EQ(height, 36u);
    }
    // A file that is no picture, and a header cut short, are both refused rather than guessed at.
    uint32_t width = 7;
    uint32_t height = 7;
    EXPECT_FALSE(ReadImageSize("not a picture at all", width, height));
    EXPECT_EQ(width, 0u);
    EXPECT_EQ(height, 0u);
}

// One Matroska file carrying a single JPEG frame, muxed from the picture the encoder wrote: the frame is put in a
// packet with no interleaving and no re-encoding, which is exactly what a demuxer hands a decoder and what makes this
// row a test of the decode path rather than of a fixture.
bool WriteJpegContainer(const std::filesystem::path& jpeg, const std::filesystem::path& container, std::string& why) {
    const std::string frame = ReadBytes(jpeg, 4 * 1024 * 1024);
    if (frame.empty()) {
        why = "the frame";
        return false;
    }
    AVFormatContext* format = nullptr;
    if (avformat_alloc_output_context2(&format, nullptr, "matroska", container.string().c_str()) < 0 ||
        format == nullptr) {
        why = "avformat_alloc_output_context2";
        return false;
    }
    AVStream* stream = avformat_new_stream(format, nullptr);
    if (stream == nullptr) {
        avformat_free_context(format);
        why = "avformat_new_stream";
        return false;
    }
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = AV_CODEC_ID_MJPEG;
    stream->codecpar->width = 64;
    stream->codecpar->height = 36;
    stream->codecpar->format = AV_PIX_FMT_YUVJ420P;
    stream->time_base = AVRational{1, 1000};
    bool ok = avio_open(&format->pb, container.string().c_str(), AVIO_FLAG_WRITE) >= 0 &&
              avformat_write_header(format, nullptr) >= 0;
    if (ok) {
        AVPacket* packet = av_packet_alloc();
        ok = packet != nullptr && av_new_packet(packet, static_cast<int>(frame.size())) >= 0;
        if (ok) {
            std::memcpy(packet->data, frame.data(), frame.size());
            packet->stream_index = stream->index;
            packet->pts = 0;
            packet->dts = 0;
            packet->duration = 1000;
            packet->flags = AV_PKT_FLAG_KEY;
            ok = av_interleaved_write_frame(format, packet) >= 0 && av_write_trailer(format) >= 0;
        }
        av_packet_free(&packet);
    }
    if (format->pb != nullptr)
        avio_closep(&format->pb);
    avformat_free_context(format);
    if (!ok)
        why = "the container";
    return ok;
}

TEST_F(AgentThumbnailTest, DecodesAKeyframeFromAPictureInAContainer) {
    // A 64x36 JPEG built by this build's own encoder, put in a container, then decoded back into a 32x18 box.
    ThumbnailImage image;
    image.width = 64;
    image.height = 36;
    image.pixels.assign(static_cast<size_t>(image.width) * image.height * 4, 0x20);
    for (size_t index = 3; index < image.pixels.size(); index += 4)
        image.pixels[index] = 0xFF;
    const std::filesystem::path jpeg = base_ / "frame.jpeg";
    uint64_t jpeg_bytes = 0;
    std::string why;
    ASSERT_TRUE(EncodeImage(image, /*png=*/false, jpeg.wstring(), jpeg_bytes, why)) << why;
    const std::filesystem::path container = base_ / "frame.mkv";
    ASSERT_TRUE(WriteJpegContainer(jpeg, container, why)) << why;
    ThumbnailImage decoded;
    ASSERT_TRUE(DecodeKeyframe(container.wstring(), 32, 32, decoded, why)) << why;
    EXPECT_EQ(decoded.width, 32u);
    EXPECT_EQ(decoded.height, 18u);
    ASSERT_EQ(decoded.pixels.size(), static_cast<size_t>(32) * 18 * 4);
    for (size_t index = 3; index < decoded.pixels.size(); index += 4)
        EXPECT_EQ(decoded.pixels[index], 0xFF) << "the alpha byte at " << index;
    // A box no smaller than the source keeps the source's own pixels rather than enlarging them.
    ThumbnailImage kept;
    ASSERT_TRUE(DecodeKeyframe(container.wstring(), 640, 640, kept, why)) << why;
    EXPECT_EQ(kept.width, 64u);
    EXPECT_EQ(kept.height, 36u);
    // The level is the process's own, and builds run beside each other: the last one puts back what was there.
    const int level = av_log_get_level();
    {
        auto first = std::make_unique<ce::frontend::agent::QuietCodecLog>();
        const ce::frontend::agent::QuietCodecLog second;
        first.reset();
        EXPECT_EQ(av_log_get_level(), AV_LOG_QUIET);
    }
    EXPECT_EQ(av_log_get_level(), level);
}

TEST_F(AgentThumbnailTest, TheProductsOwnStepsStoreASmallJpegOfALargeScreenshot) {
    // Windows' own thumbnail provider, the scaler and the encoder over a detailed 4K picture, which is the case the
    // cache grew by up to 2 MB for.
    ThumbnailImage image;
    image.width = 3840;
    image.height = 2160;
    image.pixels.resize(static_cast<size_t>(image.width) * image.height * 4);
    uint32_t noise = 1;
    for (size_t index = 0; index < image.pixels.size(); index += 4) {
        noise = noise * 1664525u + 1013904223u;
        const size_t pixel = index / 4;
        image.pixels[index] = static_cast<uint8_t>((pixel % image.width) / 15 + (noise >> 28));
        image.pixels[index + 1] = static_cast<uint8_t>((pixel / image.width) / 9 + (noise >> 28));
        image.pixels[index + 2] = static_cast<uint8_t>(noise >> 27);
        image.pixels[index + 3] = 0xFF;
    }
    uint64_t written = 0;
    std::string why;
    ASSERT_TRUE(EncodeImage(image, /*png=*/true, (out_ / "shot.png").wstring(), written, why)) << why;
    ThumbnailImage probe;
    if (!ce::frontend::agent::ShellThumbnail((out_ / "shot.png").wstring(), 960, 540, probe, why))
        GTEST_SKIP() << "this session has no thumbnail provider for PNG: " << why;
    AgentThumbnailOptions options = ce::frontend::agent::AgentThumbnailDefaults(roots_);
    options.cache_root = cache_.wstring();
    AgentThumbnail body(std::move(options));
    const AgentFrame reply = body.Thumbnail(Request(out_ / "shot.png", 960, 540));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], 960);
    EXPECT_EQ(reply.fields[1], 540);
    EXPECT_EQ(reply.strings[1], "jpeg");
    EXPECT_LT(reply.fields[2], 200 * 1024) << "the shell answered " << probe.width << "x" << probe.height;
    RecordProperty("shell_width", static_cast<int>(probe.width));
    RecordProperty("bytes", static_cast<int>(reply.fields[2]));
    std::printf("[ thumbnail] shell %ux%u, stored %lld bytes\n", probe.width, probe.height,
                static_cast<long long>(reply.fields[2]));
}

// A 4K picture of more detail than a game frame has still fits the bound; over it, the page would keep the tile's.
TEST_F(AgentThumbnailTest, APreviewForTheWholeScreenKeepsItsPixelsAndFitsTheBound) {
    ThumbnailImage image;
    image.width = 3840;
    image.height = 2160;
    image.pixels.resize(static_cast<size_t>(image.width) * image.height * 4);
    uint32_t noise = 1;
    for (size_t index = 0; index < image.pixels.size(); index += 4) {
        noise = noise * 1664525u + 1013904223u;
        const size_t pixel = index / 4;
        image.pixels[index] = static_cast<uint8_t>((pixel % image.width) / 16 + (noise >> 28));
        image.pixels[index + 1] = static_cast<uint8_t>((pixel / image.width) / 10 + (noise >> 28));
        image.pixels[index + 2] = static_cast<uint8_t>(100 + (noise >> 28));
        image.pixels[index + 3] = 0xFF;
    }
    Scripted scripted;
    AgentThumbnailOptions options = OptionsOf(roots_, cache_, scripted);
    options.shell = [&image](const std::wstring&, uint32_t, uint32_t, ThumbnailImage& out, std::string&) {
        out = image;
        return true;
    };
    options.encode = EncodeImage;
    AgentThumbnail body(std::move(options));
    const AgentFrame reply = body.Thumbnail(Request(out_ / "clip.mp4", 3840, 2160));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], 3840);
    EXPECT_EQ(reply.fields[1], 2160);
    EXPECT_EQ(reply.strings[1], "jpeg");
    std::printf("[ thumbnail] 3840x2160 preview, stored %lld bytes\n", static_cast<long long>(reply.fields[2]));
}

TEST_F(AgentThumbnailTest, ShellThumbnailRefusesAFileThatIsNotThere) {
    ThumbnailImage out;
    std::string why;
    EXPECT_FALSE(ce::frontend::agent::ShellThumbnail((base_ / "missing.mp4").wstring(), 320, 320, out, why));
    EXPECT_FALSE(why.empty());
}

}  // namespace
