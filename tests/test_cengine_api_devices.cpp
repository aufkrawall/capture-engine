// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The contract of ce_enumerate_audio_endpoints / _cameras / _encoders (include/cengine/cengine.h, API 2.3): the
// argument checks, the capacity and count rule, the id and name rules, and the encoder table over the machine's
// adapter vendors and the Media Foundation transforms Windows registered. Driven through injected providers, so no
// audio endpoint, camera or GPU is touched, the way test_cengine_api_monitors.cpp drives ce_enumerate_monitors.
#include "runtime/api/device_lists.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

using ce::devices::AdapterVendors;
using ce::devices::AudioEndpoint;
using ce::devices::Camera;
using ce::devices::MediaFoundationEncoders;

constexpr uint32_t kAudioItemSize = sizeof(ce_audio_endpoint_info_t);
constexpr uint32_t kCameraItemSize = sizeof(ce_camera_info_t);
constexpr uint32_t kEncoderItemSize = sizeof(ce_encoder_info_t);
constexpr uint32_t kEncoderCapacity = 32;

constexpr uint32_t kNvidiaVendorId = 0x10DE;
constexpr uint32_t kAmdVendorId = 0x1002;
constexpr uint32_t kIntelVendorId = 0x8086;

// The video encoder names tools/build/build_ffmpeg.py enables with --enable-encoder=: the set a Video.encoder setting
// may store, because the media path resolves an encoder by exactly this name. The audio encoders the same script
// enables (aac, libopus, flac, alac, pcm_*) are left out, as no video setting names them.
const std::vector<std::string>& EnabledVideoEncoders() {
    static const std::vector<std::string> names = {
        "h264_nvenc", "hevc_nvenc", "av1_nvenc", "h264_amf", "hevc_amf", "av1_amf",
        "h264_qsv",   "hevc_qsv",   "av1_qsv",   "vp9_qsv",  "h264_mf",  "hevc_mf",
        "av1_mf",     "libaom_av1", "libsvtav1",
    };
    return names;
}

bool IsEnabledVideoEncoder(const char* name) {
    const std::vector<std::string>& names = EnabledVideoEncoders();
    return std::find(names.begin(), names.end(), name) != names.end();
}

AudioEndpoint Endpoint(std::string id, std::string name, bool capture, bool isDefault) {
    AudioEndpoint endpoint;
    endpoint.id = std::move(id);
    endpoint.name = std::move(name);
    endpoint.capture = capture;
    endpoint.isDefault = isDefault;
    return endpoint;
}

Camera VideoCapture(std::string id, std::string name) {
    Camera camera;
    camera.id = std::move(id);
    camera.name = std::move(name);
    camera.isDefault = false;
    return camera;
}

// Every byte set, so a field the call wrote is distinguishable from one it left alone.
template <class Item>
Item Sentinel() {
    Item item{};
    std::memset(&item, 0xCD, sizeof(item));
    return item;
}

// One row of the encoder list as the call returned it, so a test can look rows up by what a settings page knows.
std::vector<ce_encoder_info_t> EncoderRows(const ce_encoder_info_t* items, uint32_t count) {
    return std::vector<ce_encoder_info_t>(items, items + count);
}

const ce_encoder_info_t* FindEncoder(const std::vector<ce_encoder_info_t>& rows, const char* id, int32_t codec) {
    for (const ce_encoder_info_t& row : rows) {
        if (std::strcmp(row.id, id) == 0 && row.codec == codec)
            return &row;
    }
    return nullptr;
}

const ce_encoder_info_t* FindEncoderById(const std::vector<ce_encoder_info_t>& rows, const char* id) {
    for (const ce_encoder_info_t& row : rows) {
        if (std::strcmp(row.id, id) == 0)
            return &row;
    }
    return nullptr;
}

// A provider that stands in for the OS. `queries` records whether the rules asked for it at all.
struct FakeDevices {
    std::vector<AudioEndpoint> audio;
    std::vector<Camera> cameras;
    AdapterVendors vendors;
    MediaFoundationEncoders encoders;
    bool audioFails = false;
    bool cameraFails = false;
    bool vendorsFail = false;
    bool encodersFail = false;
    int audioQueries = 0;
    int cameraQueries = 0;
    int vendorQueries = 0;
    int encoderQueries = 0;

    ce::devices::AudioEndpointListing Audio() {
        return [this](std::vector<AudioEndpoint>& out) {
            ++audioQueries;
            out = audio;
            return !audioFails;
        };
    }
    ce::devices::CameraListing Cameras() {
        return [this](std::vector<Camera>& out) {
            ++cameraQueries;
            out = cameras;
            return !cameraFails;
        };
    }
    ce::devices::AdapterVendorListing Vendors() {
        return [this](AdapterVendors& out) {
            ++vendorQueries;
            out = vendors;
            return !vendorsFail;
        };
    }
    ce::devices::MediaFoundationEncoderListing MediaFoundation() {
        return [this](MediaFoundationEncoders& out) {
            ++encoderQueries;
            out = encoders;
            return !encodersFail;
        };
    }

    // A machine with an adapter of every vendor and every Media Foundation encoder registered.
    static FakeDevices FullyEquipped() {
        FakeDevices devices;
        devices.vendors = {kNvidiaVendorId, kAmdVendorId, kIntelVendorId};
        devices.encoders = MediaFoundationEncoders{true, true, true, {}};
        return devices;
    }
};

// The whole encoder list over the fake providers. The call must answer CE_OK: the table is static, so a failure here
// would leave the expectations about it with nothing to check.
std::vector<ce_encoder_info_t> EncoderList(FakeDevices& devices) {
    ce_encoder_info_t items[kEncoderCapacity] = {};
    uint32_t count = 0;
    EXPECT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), items, kEncoderItemSize,
                                             kEncoderCapacity, &count),
              CE_OK);
    return EncoderRows(items, std::min(count, kEncoderCapacity));
}

}  // namespace

TEST(CengineApiDevicesTest, ArgumentsAreCheckedBeforeTheProviderRuns) {
    FakeDevices devices;
    devices.audio = {Endpoint("a", "A", false, true)};
    devices.cameras = {VideoCapture("cam", "Cam")};
    devices.vendors = {kNvidiaVendorId};

    ce_audio_endpoint_info_t audio[2];
    ce_camera_info_t cameras[2];
    ce_encoder_info_t encoders[2];
    uint32_t count = 0;
    EXPECT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), audio, kAudioItemSize - 1, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), audio, kAudioItemSize + 4, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), audio, kAudioItemSize, 2, nullptr),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), nullptr, kAudioItemSize, 1, &count),
              CE_E_INVALID_ARGUMENT);

    EXPECT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), cameras, kCameraItemSize - 1, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), cameras, kCameraItemSize + 4, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), cameras, kCameraItemSize, 2, nullptr),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), nullptr, kCameraItemSize, 1, &count),
              CE_E_INVALID_ARGUMENT);

    EXPECT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), encoders,
                                             kEncoderItemSize - 1, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), encoders,
                                             kEncoderItemSize + 4, 2, &count),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), encoders, kEncoderItemSize,
                                             2, nullptr),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), nullptr, kEncoderItemSize,
                                             1, &count),
              CE_E_INVALID_ARGUMENT);

    EXPECT_EQ(devices.audioQueries, 0) << "a refused call asks the OS for nothing";
    EXPECT_EQ(devices.cameraQueries, 0);
    EXPECT_EQ(devices.vendorQueries, 0);
    EXPECT_EQ(devices.encoderQueries, 0);
}

TEST(CengineApiDevicesTest, TheCountIsTheTotalAndOnlyCapacityItemsAreFilled) {
    FakeDevices devices;
    devices.audio = {Endpoint("render-id", "Speakers", false, true),
                     Endpoint("mic-id", "Microphone", true, false),
                     Endpoint("mic2-id", "Second microphone", true, false)};
    ce_audio_endpoint_info_t items[3] = {Sentinel<ce_audio_endpoint_info_t>(), Sentinel<ce_audio_endpoint_info_t>(),
                                         Sentinel<ce_audio_endpoint_info_t>()};
    uint32_t count = 0;
    ASSERT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), items, kAudioItemSize, 2, &count), CE_OK);
    EXPECT_EQ(count, 3u) << "the total, even though only two fit";
    EXPECT_STREQ(items[0].id, "render-id");
    EXPECT_STREQ(items[0].name, "Speakers");
    EXPECT_EQ(items[0].kind, CE_AUDIO_ENDPOINT_RENDER);
    EXPECT_EQ(items[0].is_default, 1u);
    EXPECT_STREQ(items[1].id, "mic-id");
    EXPECT_EQ(items[1].kind, CE_AUDIO_ENDPOINT_CAPTURE);
    EXPECT_EQ(items[1].is_default, 0u);
    EXPECT_EQ(items[2].id[0], static_cast<char>(0xCD)) << "nothing is written beyond capacity";
}

TEST(CengineApiDevicesTest, ACapacityOfZeroIsACountQueryAndNoDeviceIsZero) {
    FakeDevices devices;
    devices.audio = {Endpoint("one", "One", false, false), Endpoint("two", "Two", true, false)};
    devices.cameras = {VideoCapture("cam", "Cam")};
    devices.vendors = {};
    uint32_t count = 99;
    ASSERT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), nullptr, kAudioItemSize, 0, &count), CE_OK);
    EXPECT_EQ(count, 2u);
    count = 99;
    ASSERT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), nullptr, kCameraItemSize, 0, &count), CE_OK);
    EXPECT_EQ(count, 1u);
    count = 99;
    ASSERT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), nullptr, kEncoderItemSize,
                                             0, &count),
              CE_OK);
    EXPECT_GT(count, 0u) << "the table never disappears, whoever the machine's vendors are";

    FakeDevices empty;
    count = 99;
    ASSERT_EQ(ce::devices::EnumerateAudioEndpoints(empty.Audio(), nullptr, kAudioItemSize, 0, &count), CE_OK);
    EXPECT_EQ(count, 0u) << "a machine without an endpoint has an empty list, not an error";
    count = 99;
    ASSERT_EQ(ce::devices::EnumerateCameras(empty.Cameras(), nullptr, kCameraItemSize, 0, &count), CE_OK);
    EXPECT_EQ(count, 0u);
}

TEST(CengineApiDevicesTest, AnAudioOrCameraQueryThatCannotRunIsAnErrorRatherThanAnEmptyList) {
    FakeDevices devices;
    devices.audio = {Endpoint("one", "One", false, true)};
    devices.cameras = {VideoCapture("cam", "Cam")};
    devices.audioFails = true;
    devices.cameraFails = true;
    ce_audio_endpoint_info_t audio[1];
    ce_camera_info_t cameras[1];
    uint32_t count = 99;
    EXPECT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), audio, kAudioItemSize, 1, &count), CE_E_INTERNAL);
    EXPECT_EQ(count, 0u);
    count = 99;
    EXPECT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), cameras, kCameraItemSize, 1, &count), CE_E_INTERNAL);
    EXPECT_EQ(count, 0u);
}

TEST(CengineApiDevicesTest, AnIdThatFitsIsKeptWholeAndOneThatDoesNotFitIsSkippedNotCut) {
    const std::string fits(255, 'x');     // id[256]: 255 characters and the terminator
    const std::string tooLong(256, 'y');  // one character too many: skipped, never returned as a prefix
    FakeDevices devices;
    devices.cameras = {VideoCapture(tooLong, "Skipped"), VideoCapture(fits, "Kept"),
                       VideoCapture("after", "Also kept")};
    ce_camera_info_t items[3] = {Sentinel<ce_camera_info_t>(), Sentinel<ce_camera_info_t>(),
                                 Sentinel<ce_camera_info_t>()};
    uint32_t count = 0;
    ASSERT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), items, kCameraItemSize, 3, &count), CE_OK);
    ASSERT_EQ(count, 2u) << "the skipped camera is not counted";
    EXPECT_EQ(std::string(items[0].id), fits);
    EXPECT_STREQ(items[0].name, "Kept");
    EXPECT_STREQ(items[1].id, "after");
    EXPECT_STREQ(items[1].name, "Also kept");
}

TEST(CengineApiDevicesTest, ANameLongerThanItsFieldIsCutAtACharacterBoundary) {
    // name[128] holds 127 bytes and the terminator. Two-byte characters (U+00E9) cut at 127 bytes would leave half a
    // character, so the cut backs up to 126 bytes.
    const std::string ascii(200, 'n');
    std::string twoByte;
    for (int i = 0; i < 100; ++i)
        twoByte += "\xC3\xA9";
    FakeDevices devices;
    devices.audio = {Endpoint("a", ascii, false, false), Endpoint("b", twoByte, true, false)};
    devices.cameras = {VideoCapture("camera", twoByte)};
    ce_audio_endpoint_info_t audio[2] = {Sentinel<ce_audio_endpoint_info_t>(), Sentinel<ce_audio_endpoint_info_t>()};
    ce_camera_info_t cameras[1] = {Sentinel<ce_camera_info_t>()};
    uint32_t count = 0;
    ASSERT_EQ(ce::devices::EnumerateAudioEndpoints(devices.Audio(), audio, kAudioItemSize, 2, &count), CE_OK);
    ASSERT_EQ(count, 2u);
    EXPECT_EQ(std::strlen(audio[0].name), 127u);
    EXPECT_EQ(std::strlen(audio[1].name), 126u);
    EXPECT_EQ(std::string(audio[1].name), twoByte.substr(0, 126));
    ASSERT_EQ(ce::devices::EnumerateCameras(devices.Cameras(), cameras, kCameraItemSize, 1, &count), CE_OK);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(std::string(cameras[0].name), twoByte.substr(0, 126));
}

TEST(CengineApiDevicesTest, EveryRowIsAnEncoderNameTheMediaPathResolves) {
    FakeDevices devices = FakeDevices::FullyEquipped();
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);
    ASSERT_FALSE(rows.empty());
    for (const ce_encoder_info_t& row : rows) {
        EXPECT_TRUE(IsEnabledVideoEncoder(row.id))
            << row.id << " is not a name tools/build/build_ffmpeg.py enables, so Video.encoder cannot resolve it";
        EXPECT_NE(row.id[0], '\0') << "a row without an id is no choice a page could offer";
        EXPECT_NE(row.name[0], '\0');
        EXPECT_GE(row.codec, CE_ENCODER_CODEC_H264);
        EXPECT_LE(row.codec, CE_ENCODER_CODEC_AV1) << "only the codecs CE_ENCODER_CODEC_* names";
    }
    // One row per encoder and codec: a second row for one pair would offer the same choice twice.
    for (size_t first = 0; first < rows.size(); ++first) {
        for (size_t second = first + 1; second < rows.size(); ++second) {
            const bool same = std::strcmp(rows[first].id, rows[second].id) == 0 &&
                              rows[first].codec == rows[second].codec;
            EXPECT_FALSE(same) << rows[first].id << " appears twice for codec " << rows[first].codec;
        }
    }
    // Every encoder and codec this build compiles is offered.
    for (const char* id : {"h264_nvenc", "hevc_nvenc", "av1_nvenc", "h264_amf", "hevc_amf", "av1_amf", "h264_qsv",
                           "hevc_qsv", "av1_qsv", "h264_mf", "hevc_mf", "av1_mf", "libsvtav1"}) {
        EXPECT_NE(FindEncoderById(rows, id), nullptr) << id << " is enabled by tools/build/build_ffmpeg.py";
    }
    // And the names that are enabled there and still must not appear as a row, each for its own reason.
    EXPECT_EQ(FindEncoderById(rows, "vp9_qsv"), nullptr) << "ce_encoder_info_t has no VP9 codec";
    EXPECT_EQ(FindEncoderById(rows, "libaom_av1"), nullptr) << "libaom_av1 is the AVIF and screenshot encoder";
    EXPECT_EQ(FindEncoderById(rows, "libx264"), nullptr) << "this build compiles no libx264";
    EXPECT_EQ(FindEncoderById(rows, "libx265"), nullptr) << "this build compiles no libx265";
    EXPECT_EQ(FindEncoderById(rows, "nvenc"), nullptr) << "a stored value is the FFmpeg encoder name";
    EXPECT_EQ(FindEncoderById(rows, "quicksync"), nullptr);
    EXPECT_EQ(FindEncoderById(rows, "svt_av1"), nullptr);
}

TEST(CengineApiDevicesTest, AFixedFunctionRowFollowsTheCodecsItsDriverRegistered) {
    FakeDevices devices;
    devices.vendors = {kNvidiaVendorId, 0x8086};
    devices.encoders = MediaFoundationEncoders{true, true, true, {}};
    using ce::devices::EncoderCodec;
    // A GTX 1080: the driver registered H.264 and HEVC and no AV1. The Intel driver beside it registered nothing.
    devices.encoders.hardware = {{kNvidiaVendorId, EncoderCodec::kH264}, {kNvidiaVendorId, EncoderCodec::kHevc}};
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);
    const struct {
        const char* id;
        uint32_t available;
    } expected[] = {{"h264_nvenc", 1u}, {"hevc_nvenc", 1u}, {"av1_nvenc", 0u}, {"av1_qsv", 1u}, {"av1_amf", 0u}};
    for (const auto& want : expected) {
        const ce_encoder_info_t* row = FindEncoderById(rows, want.id);
        ASSERT_NE(row, nullptr) << want.id;
        EXPECT_EQ(row->available, want.available) << want.id;
    }
}

TEST(CengineApiDevicesTest, AFixedFunctionRowOfASilentDriverAnswersFromItsVendor) {
    FakeDevices devices;
    devices.vendors = {kNvidiaVendorId};
    devices.encoders = MediaFoundationEncoders{true, true, true, {}};
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);

    // This driver registered no transform of its own, so nothing speaks against any codec; what really opens is decided
    // when a recording starts (mediaengine/video/encoder_auto_select.cpp).
    for (const char* id : {"h264_nvenc", "hevc_nvenc", "av1_nvenc"}) {
        const ce_encoder_info_t* row = FindEncoderById(rows, id);
        ASSERT_NE(row, nullptr) << id;
        EXPECT_EQ(row->hardware, 1u);
        EXPECT_EQ(row->available, 1u) << id << " needs only an adapter of its vendor, and this machine has one";
    }
    for (const char* id : {"h264_amf", "hevc_amf", "av1_amf", "h264_qsv", "hevc_qsv", "av1_qsv"}) {
        const ce_encoder_info_t* row = FindEncoderById(rows, id);
        ASSERT_NE(row, nullptr) << id;
        EXPECT_EQ(row->hardware, 1u);
        EXPECT_EQ(row->available, 0u) << id << " has no adapter of its vendor on this machine";
    }
}

TEST(CengineApiDevicesTest, AVendorNeutralRowNeverAnswersFromAnAdapter) {
    FakeDevices devices;
    devices.encoders = MediaFoundationEncoders{true, true, true, {}};  // no adapter of any vendor
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);
    for (const char* id : {"h264_mf", "hevc_mf", "av1_mf", "libsvtav1"}) {
        const ce_encoder_info_t* row = FindEncoderById(rows, id);
        ASSERT_NE(row, nullptr) << id;
        EXPECT_EQ(row->hardware, 0u);
        EXPECT_EQ(row->available, 1u) << id << " needs no adapter of any vendor";
    }
    for (const char* id : {"h264_nvenc", "hevc_amf", "av1_qsv"}) {
        const ce_encoder_info_t* row = FindEncoderById(rows, id);
        ASSERT_NE(row, nullptr) << id;
        EXPECT_EQ(row->available, 0u) << "no adapter of that vendor is present";
    }
}

TEST(CengineApiDevicesTest, AMediaFoundationRowFollowsItsRegisteredTransform) {
    // Windows 10 without the HEVC Video Extensions and without the AV1 Video Extension has the H.264 encoder MFT and
    // nothing else, so two of the three mf rows must be off on that machine.
    FakeDevices devices;
    devices.encoders = MediaFoundationEncoders{true, false, false, {}};
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);
    const ce_encoder_info_t* h264 = FindEncoder(rows, "h264_mf", CE_ENCODER_CODEC_H264);
    ASSERT_NE(h264, nullptr);
    EXPECT_EQ(h264->hardware, 0u);
    EXPECT_EQ(h264->available, 1u) << "the encoder MFT Windows itself provides";
    const ce_encoder_info_t* hevc = FindEncoder(rows, "hevc_mf", CE_ENCODER_CODEC_HEVC);
    ASSERT_NE(hevc, nullptr);
    EXPECT_EQ(hevc->available, 0u) << "no HEVC transform without the HEVC Video Extensions";
    const ce_encoder_info_t* av1 = FindEncoder(rows, "av1_mf", CE_ENCODER_CODEC_AV1);
    ASSERT_NE(av1, nullptr);
    EXPECT_EQ(av1->available, 0u) << "no AV1 transform without the AV1 Video Extension";

    // A probe that cannot run claims nothing: the rows stay, the answer is 0 and the call is still a success.
    FakeDevices blocked;
    blocked.encodersFail = true;
    for (const ce_encoder_info_t& row : EncoderList(blocked)) {
        if (row.hardware != 0u || std::strcmp(row.id, "libsvtav1") == 0)
            continue;
        EXPECT_EQ(row.available, 0u) << row.id << ": an unreadable transform list is not a yes";
    }
}

TEST(CengineApiDevicesTest, AStalledAdapterReadKeepsTheRowsThatDoNotNeedIt) {
    FakeDevices devices;
    devices.vendorsFail = true;
    devices.encoders = MediaFoundationEncoders{true, false, false, {}};
    const std::vector<ce_encoder_info_t> rows = EncoderList(devices);
    ASSERT_FALSE(rows.empty()) << "a machine without DXGI still gets the encoders Windows provides";
    for (const ce_encoder_info_t& row : rows) {
        if (row.hardware != 0u)
            EXPECT_EQ(row.available, 0u) << row.id << ": without the read no vendor is present";
    }
    const ce_encoder_info_t* h264 = FindEncoder(rows, "h264_mf", CE_ENCODER_CODEC_H264);
    ASSERT_NE(h264, nullptr);
    EXPECT_EQ(h264->available, 1u) << "the vendor-neutral rows do not depend on the adapter read";
    const ce_encoder_info_t* svt = FindEncoder(rows, "libsvtav1", CE_ENCODER_CODEC_AV1);
    ASSERT_NE(svt, nullptr);
    EXPECT_EQ(svt->available, 1u);
    EXPECT_EQ(devices.vendorQueries, 1) << "the failed read is not retried once per row";
}

TEST(CengineApiDevicesTest, TheMachineIsReadOncePerCallAndNeverTwiceForOneList) {
    FakeDevices devices = FakeDevices::FullyEquipped();
    ce_encoder_info_t items[kEncoderCapacity] = {};
    uint32_t count = 0;
    ASSERT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), items, kEncoderItemSize,
                                             kEncoderCapacity, &count),
              CE_OK);
    EXPECT_EQ(devices.vendorQueries, 1) << "one adapter read answers every row";
    EXPECT_EQ(devices.encoderQueries, 1) << "one transform read answers every Media Foundation row";
    ASSERT_EQ(ce::devices::EnumerateEncoders(devices.Vendors(), devices.MediaFoundation(), items, kEncoderItemSize,
                                             kEncoderCapacity, &count),
              CE_OK);
    EXPECT_EQ(devices.vendorQueries, 2) << "the read is cached per call, not across calls: a driver change shows";
    EXPECT_EQ(devices.encoderQueries, 2);
}
