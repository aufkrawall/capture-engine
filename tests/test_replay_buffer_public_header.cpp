// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The public replay header has to be complete enough on its own. This translation unit never includes
// replay_buffer_internal.h, yet it owns a std::unique_ptr<ReplaySnapshot> - exactly what every caller of
// SnapshotForSave()/WriteSnapshotToFile() does. An incomplete ReplaySnapshot would fail std::default_delete here.

#include <gtest/gtest.h>

#include "mediaengine/mux/replay_buffer.h"

#include <memory>
#include <utility>

namespace {

TEST(ReplayBufferPublicHeaderTest, SnapshotHandleIsCompleteWithoutTheInternalHeader) {
    ce::mux::ReplayBuffer buffer;
    std::unique_ptr<ce::mux::ReplaySnapshot> snapshot;
    // Unconfigured, so the ring refuses; the handle itself still has to construct and destroy.
    EXPECT_FALSE(buffer.SnapshotForSave(snapshot));
    EXPECT_TRUE(snapshot == nullptr);
    EXPECT_FALSE(buffer.IsConfigured());

    std::unique_ptr<ce::mux::ReplaySnapshot> moved = std::move(snapshot);
    EXPECT_TRUE(moved == nullptr);
    moved.reset();
    buffer.Reset();
    EXPECT_EQ(buffer.GetStats().gopCount, 0u);
}

}  // namespace
