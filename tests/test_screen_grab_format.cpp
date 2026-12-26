#include <gtest/gtest.h>

#include "captureengine/media/screen_grab_format.h"

using ce::display_color::Mode;

TEST(ScreenGrabFormatTest, AKnownDisplayIsCapturedAsWhatItShows) {
    const ScreenGrabFormat hdr = SelectScreenGrabFormat(Mode::kHdr, 10, false);
    EXPECT_TRUE(hdr.hdr);
    EXPECT_TRUE(hdr.highPrecision);
    EXPECT_EQ(hdr.format, DXGI_FORMAT_R16G16B16A16_FLOAT);

    const ScreenGrabFormat sdr = SelectScreenGrabFormat(Mode::kSdr, 8, false);
    EXPECT_FALSE(sdr.hdr);
    EXPECT_FALSE(sdr.highPrecision);
    EXPECT_EQ(sdr.format, DXGI_FORMAT_B8G8R8A8_UNORM);

    for (const ScreenGrabFormat& tenBit :
         {SelectScreenGrabFormat(Mode::kSdr, 10, false), SelectScreenGrabFormat(Mode::kSdr, 8, true)}) {
        EXPECT_FALSE(tenBit.hdr);
        EXPECT_TRUE(tenBit.highPrecision);
        EXPECT_EQ(tenBit.format, DXGI_FORMAT_R10G10B10A2_UNORM);
    }
}

// The query fails while the display switches its mode. The capture went on in 8 bits then, and an HDR desktop was cut off
// at white in the recording or image, with nothing in the log that said so.
TEST(ScreenGrabFormatTest, ADisplayNobodyKnowsLosesNothing) {
    for (const bool requireHighPrecision : {false, true}) {
        const ScreenGrabFormat unknown = SelectScreenGrabFormat(Mode::kUnknown, 8, requireHighPrecision);
        EXPECT_TRUE(unknown.hdr);
        EXPECT_TRUE(unknown.highPrecision);
        EXPECT_EQ(unknown.format, DXGI_FORMAT_R16G16B16A16_FLOAT);
    }
}
