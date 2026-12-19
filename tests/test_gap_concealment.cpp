// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The cover for holes in captured sound (mediaengine/audio/gap_concealment.h).

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "mediaengine/audio/gap_concealment.h"

namespace {

using ce::audio::GapConcealer;

// Stereo, the right channel at half the level.
std::vector<float> Tones(size_t frames, const std::vector<double>& hertz) {
    std::vector<float> sound(frames * 2);
    for (size_t frame = 0; frame < frames; ++frame) {
        double value = 0.0;
        for (const double tone : hertz)
            value += 0.3 * std::sin(2.0 * 3.14159265358979 * tone * static_cast<double>(frame) / 48000.0);
        sound[frame * 2] = static_cast<float>(value);
        sound[frame * 2 + 1] = static_cast<float>(value * 0.5);
    }
    return sound;
}

double Level(const std::vector<float>& sound) {
    double sum = 0.0;
    for (const float value : sound)
        sum += static_cast<double>(value) * value;
    return std::sqrt(sum / static_cast<double>(sound.size()));
}

TEST(GapConcealerTest, ALostPacketOfAToneIsRestored) {
    const std::vector<float> sound = Tones(4800, {440.0, 880.0});
    constexpr size_t kAt = 2400;
    for (const size_t gap : {size_t{480}, size_t{960}}) {
        SCOPED_TRACE(gap);
        GapConcealer concealer;
        for (size_t frame = 0; frame < kAt; frame += 480)
            concealer.Heard(sound.data() + frame * 2, 480, 2);
        std::vector<float> cover(gap * 2);
        ASSERT_TRUE(concealer.Fill(cover.data(), gap, sound.data() + (kAt + gap) * 2, 480, 2));
        std::vector<float> difference(gap * 2);
        for (size_t index = 0; index < difference.size(); ++index)
            difference[index] = cover[index] - sound[kAt * 2 + index];
        EXPECT_LT(Level(difference), 0.1 * Level(sound)) << "silence would be off by the whole level";
        EXPECT_EQ(concealer.Stats().bridges, 1u);
        EXPECT_EQ(concealer.Stats().samples, gap);
    }
}

// Nowhere, neither at the edges nor where the sound is repeated, does the cover jump further than the sound itself does.
TEST(GapConcealerTest, NoHoleLeavesAClick) {
    const std::vector<float> sound = Tones(24000, {97.0, 311.0, 1234.5});
    float steepest = 0.0f;
    for (size_t frame = 1; frame < 24000; ++frame)
        steepest = std::max(steepest, std::abs(sound[frame * 2] - sound[frame * 2 - 2]));
    for (const size_t gap : {size_t{48}, size_t{480}, size_t{1963}, size_t{4808}, size_t{5760}, size_t{9600}}) {
        SCOPED_TRACE(gap);
        constexpr size_t kAt = 4800;
        GapConcealer concealer;
        concealer.Heard(sound.data(), kAt, 2);
        std::vector<float> cover(gap * 2);
        const bool seamless = concealer.Fill(cover.data(), gap, sound.data() + (kAt + gap) * 2, 480, 2);
        EXPECT_EQ(seamless, gap <= GapConcealer::kLongestBridge);
        std::vector<float> all(sound.begin() + (kAt - 1) * 2, sound.begin() + kAt * 2);
        all.insert(all.end(), cover.begin(), cover.end());
        if (seamless)
            all.insert(all.end(), sound.begin() + static_cast<std::ptrdiff_t>((kAt + gap) * 2),
                       sound.begin() + static_cast<std::ptrdiff_t>((kAt + gap + 1) * 2));
        else
            EXPECT_EQ(all.back(), 0.0f);
        for (size_t frame = 1; frame < all.size() / 2; ++frame)
            ASSERT_LT(std::abs(all[frame * 2] - all[frame * 2 - 2]), 1.5f * steepest) << "frame " << frame;
    }
}

TEST(GapConcealerTest, WithoutSoundBeforeItAHoleStaysSilent) {
    const std::vector<float> sound = Tones(960, {440.0});
    GapConcealer concealer;
    std::vector<float> cover(960, 1.0f);
    EXPECT_FALSE(concealer.Fill(cover.data(), 480, sound.data(), 480, 2));
    EXPECT_EQ(Level(cover), 0.0);

    concealer.Heard(sound.data(), 960, 2);
    concealer.Reset();
    std::fill(cover.begin(), cover.end(), 1.0f);
    EXPECT_FALSE(concealer.Fill(cover.data(), 480, sound.data(), 480, 2)) << "that sound was somewhere else";
    EXPECT_EQ(Level(cover), 0.0);
}

TEST(GapConcealerTest, APauseOnlyEndsSoftly) {
    const std::vector<float> sound = Tones(4800, {440.0});
    GapConcealer concealer;
    concealer.Heard(sound.data(), 4800, 2);
    std::vector<float> cover(48000 * 2, 1.0f);
    EXPECT_FALSE(concealer.Fill(cover.data(), 48000, sound.data(), 480, 2));
    EXPECT_EQ(Level(std::vector<float>(cover.begin() + 144 * 2, cover.end())), 0.0);
    EXPECT_EQ(concealer.Stats().bridges, 0u);
}

}  // namespace
