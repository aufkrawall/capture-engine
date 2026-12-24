#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <string>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/nvenc_engines.h"

// The encoder engine count a recording's log states, and what it says split encoding makes of it.

namespace {

using ce::media::DescribeNvencEngines;
using ce::media::NvencEngines;

// NVENC's NV_ENC_SPLIT_ENCODE_MODE
constexpr int64_t kAuto = 0;
constexpr int64_t kForced = 1;
constexpr int64_t kOff = 15;

std::string Describe(int count, int64_t splitMode) {
    NvencEngines engines;
    engines.count = count;
    if (count == 0)
        engines.error = "no session (NVENC status 10)";
    return DescribeNvencEngines(engines, splitMode);
}

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

TEST(NvencEnginesTest, SaysWhetherSplittingCanDoAnything) {
    EXPECT_TRUE(Has(Describe(2, kOff), "engines=2 split_encoding: off"));
    EXPECT_TRUE(Has(Describe(2, kAuto), "engines=2 split_encoding: left to the driver"));
    EXPECT_TRUE(Has(Describe(3, kForced), "engines=3 split_encoding: forced, the driver picks the strips"));
    for (const int64_t mode : {kAuto, kForced, int64_t{2}, int64_t{4}})
        EXPECT_TRUE(Has(Describe(1, mode), "engines=1 split_encoding: without effect")) << mode;
    EXPECT_TRUE(Has(Describe(1, kOff), "engines=1 split_encoding: off"));
}

TEST(NvencEnginesTest, NoMoreStripsThanEngines) {
    EXPECT_TRUE(Has(Describe(2, 2), "forced, 2 strips"));
    EXPECT_TRUE(Has(Describe(2, 4), "forced, 2 strips"));
    EXPECT_TRUE(Has(Describe(3, 2), "forced, 2 strips"));
    EXPECT_TRUE(Has(Describe(4, 4), "forced, 4 strips"));
}

TEST(NvencEnginesTest, AnUnknownCountPromisesNothing) {
    const std::string text = Describe(0, 3);
    EXPECT_TRUE(Has(text, "engines=unknown, no session (NVENC status 10)")) << text;
    EXPECT_TRUE(Has(text, "forced, 3 strips if there is more than one")) << text;
}

TEST(NvencEnginesTest, SaysWhyItCannotAsk) {
    const NvencEngines engines = ce::media::QueryNvencEngines(nullptr);
    EXPECT_EQ(engines.count, 0);
    EXPECT_TRUE(Has(engines.error, "no device")) << engines.error;
}

// On an NVIDIA GPU. The number also tells whether the split tests of NvencQpDeltaMapTest and NvencPictureOrderTest
// really split a frame on this PC, so it is printed.
TEST(NvencEnginesTest, AsksTheDriver) {
    ce::ComGuard<ID3D11Device> device;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 device.addressof(), nullptr, nullptr)))
        GTEST_SKIP() << "no hardware device";
    const NvencEngines engines = ce::media::QueryNvencEngines(device.get());
    if (engines.count == 0 && !Has(engines.error, "no answer"))
        GTEST_SKIP() << engines.error;
    EXPECT_GE(engines.count, 1) << engines.error;
    EXPECT_TRUE(engines.error.empty()) << engines.error;
    RecordProperty("nvenc_engines", engines.count);
    std::printf("[ NVENC    ] %d engine(s), split encoding %s\n", engines.count,
                engines.count > 1 ? "is tested for real" : "falls back to one strip in the tests");
}

}  // namespace
