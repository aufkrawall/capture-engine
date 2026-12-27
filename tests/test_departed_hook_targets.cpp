#include <gtest/gtest.h>

#include "hook/hooking/departed_hook_targets.h"

namespace {

using ce::inline_hook::DepartedHookTargets;

const void* At(uintptr_t address) {
    return reinterpret_cast<const void*>(address);
}

TEST(DepartedHookTargets, OnlyAnUnloadOfTheImageAroundTheHookMarksIt) {
    DepartedHookTargets targets;
    targets.NoteHooked(At(0x11800));
    targets.NoteHooked(At(0x20000));
    EXPECT_FALSE(targets.HasDeparted(At(0x11800)));

    targets.NoteImageUnloaded(At(0x12000), 0x1000);  // the image after it
    targets.NoteImageUnloaded(At(0x10000), 0x1800);  // ends right at the hook
    EXPECT_FALSE(targets.HasDeparted(At(0x11800)));

    targets.NoteImageUnloaded(At(0x10000), 0x1801);
    EXPECT_TRUE(targets.HasDeparted(At(0x11800)));
    EXPECT_FALSE(targets.HasDeparted(At(0x20000)));
}

TEST(DepartedHookTargets, HookingTheReloadedImageStartsOver) {
    DepartedHookTargets targets;
    for (int load = 0; load < 3; ++load) {
        targets.NoteHooked(At(0x10010));
        EXPECT_FALSE(targets.HasDeparted(At(0x10010))) << load;
        targets.NoteImageUnloaded(At(0x10000), 0x1000);
        EXPECT_TRUE(targets.HasDeparted(At(0x10010))) << load;
    }
}

TEST(DepartedHookTargets, AnUnloadNeverMarksAnAddressCEDidNotHook) {
    DepartedHookTargets targets;
    targets.NoteImageUnloaded(At(0x10000), 0x1000);
    EXPECT_FALSE(targets.HasDeparted(At(0x10010)));
}

}  // namespace
