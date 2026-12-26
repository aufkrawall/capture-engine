#include <gtest/gtest.h>

#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include "common/platform/cross_thread_value.h"

namespace {

struct Source {
    ce::CrossThreadValue<bool> ready;
    ce::CrossThreadValue<int64_t> start = -1;
    ce::CrossThreadValue<uint64_t> owed;
};

TEST(CrossThreadValueTest, StandsForItsValueAndMovesWithItsStruct) {
    std::vector<Source> sources(1);
    EXPECT_FALSE(sources[0].ready);
    EXPECT_EQ(sources[0].start, -1);
    sources[0].ready = true;
    sources[0].start = 12;
    sources[0].owed += 5;
    sources.resize(40);
    EXPECT_TRUE(sources[0].ready);
    EXPECT_EQ(sources[0].start, 12);
    EXPECT_EQ(sources[0].owed, 5u);
    EXPECT_EQ(sources[39].start, -1);
}

TEST(CrossThreadValueTest, LoweringStopsAtZero) {
    ce::CrossThreadValue<uint64_t> value = 10;
    value.LowerBy(4);
    EXPECT_EQ(value, 6u);
    value.LowerBy(100);
    EXPECT_EQ(value, 0u);
}

TEST(CrossThreadValueTest, RaisingAndLoweringFromTwoThreadsLosesNothing) {
    constexpr int kRounds = 100000;
    ce::CrossThreadValue<uint64_t> value = kRounds;
    std::thread raiser([&] {
        for (int round = 0; round < kRounds; ++round)
            value += 3;
    });
    for (int round = 0; round < kRounds; ++round)
        value.LowerBy(1);
    raiser.join();
    EXPECT_EQ(value, 3u * kRounds);
}

}  // namespace
