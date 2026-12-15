#include <gtest/gtest.h>

#include <vector>

#include "hook/overlay/retired_font_atlases.h"

namespace {

using Atlases = CustomOverlay::RetiredFontAtlases<int, 4>;

class RetiredFontAtlasesTest : public ::testing::Test {
protected:
    void Draw(size_t slot) {
        atlases.NoteDraw(
            slot, [this](size_t other) { return finished[other]; }, [this](int& atlas) { released.push_back(atlas); });
    }

    Atlases atlases;
    bool finished[4] = {};
    std::vector<int> released;
};

TEST_F(RetiredFontAtlasesTest, AnAtlasLivesUntilEverySlotThatSampledItIsTakenAgain) {
    Draw(0);
    Draw(1);
    atlases.Retire(7);
    EXPECT_TRUE(released.empty()) << "both draws may still be running";
    Draw(2);
    Draw(3);
    Draw(0);
    EXPECT_TRUE(released.empty()) << "slot 1 still holds a draw that samples it";
    Draw(1);
    EXPECT_EQ(released, std::vector<int>{7});
    EXPECT_EQ(atlases.Count(), 0u);
}

TEST_F(RetiredFontAtlasesTest, EachReloadWaitsOnlyForItsOwnDraws) {
    Draw(0);
    atlases.Retire(1);
    Draw(1);
    atlases.Retire(2);
    Draw(1);
    EXPECT_EQ(released, std::vector<int>{2}) << "the older atlas is still sampled from slot 0";
    Draw(0);
    EXPECT_EQ(released, (std::vector<int>{2, 1}));
}

// A route change can leave a slot unused for the rest of the session; its own completion proof releases the atlas.
TEST_F(RetiredFontAtlasesTest, AProvedSlotDoesNotHaveToBeTakenAgain) {
    Draw(3);
    atlases.Retire(5);
    Draw(0);
    EXPECT_TRUE(released.empty());
    finished[3] = true;
    Draw(0);
    EXPECT_EQ(released, std::vector<int>{5});
}

// The proof belongs to the slot's newest draw, so the current atlas is never released by it.
TEST_F(RetiredFontAtlasesTest, AnAtlasReplacedBeforeAnyDrawGoesWithTheNextDraw) {
    atlases.Retire(9);
    Draw(0);
    EXPECT_EQ(released, std::vector<int>{9});
}

TEST_F(RetiredFontAtlasesTest, AnUploadWithoutALaterDrawIsKeptUntilShutdown) {
    atlases.NoteUploadOutsideDraw();
    atlases.Retire(1);
    for (int round = 0; round < 3; ++round) {
        for (size_t slot = 0; slot < 4; ++slot)
            Draw(slot);
    }
    EXPECT_TRUE(released.empty()) << "nothing proves that upload finished";

    // With a draw after the upload, that draw's slot proves both.
    atlases.NoteUploadOutsideDraw();
    Draw(0);
    atlases.Retire(2);
    for (size_t slot = 0; slot < 4; ++slot)
        Draw(slot);
    EXPECT_EQ(released, std::vector<int>{2});

    atlases.ReleaseAll([this](int& atlas) { released.push_back(atlas); });
    EXPECT_EQ(released, (std::vector<int>{2, 1}));
    EXPECT_EQ(atlases.Count(), 0u);
}

}  // namespace
