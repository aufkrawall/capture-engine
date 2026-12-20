#include <gtest/gtest.h>

#include "hook/streamline/streamline_runtime_policy.h"

namespace {

// slDLSSGState is allocated by the GAME, so a field above its structVersion is
// memory the game never reserved. Session `20260919_223111` read the version-4
// bIsDynamicMFGSupported byte out of Talos Principle 2's version-3 struct, got
// 0, and reported "dynamic MFG NOT supported" while DLSS-G was demonstrably
// alternating 2x/3x/4x to hold ~139.6 fps.
TEST(StreamlineRuntimePolicyTest, DLSSGStateOptionalFieldsAreGatedOnTheGamesStructVersion) {
    using ce::streamline_runtime_policy::DLSSGStateCarriesDynamicMFGSupport;
    using ce::streamline_runtime_policy::DLSSGStateCarriesVsyncSupport;

    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(1));
    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(2));
    // The exact version that produced the false report.
    EXPECT_FALSE(DLSSGStateCarriesDynamicMFGSupport(3));
    EXPECT_TRUE(DLSSGStateCarriesDynamicMFGSupport(4));
    // A newer game struct still carries every older field.
    EXPECT_TRUE(DLSSGStateCarriesDynamicMFGSupport(5));

    EXPECT_FALSE(DLSSGStateCarriesVsyncSupport(1));
    EXPECT_TRUE(DLSSGStateCarriesVsyncSupport(2));
    EXPECT_TRUE(DLSSGStateCarriesVsyncSupport(4));
}

TEST(StreamlineRuntimePolicyTest, DLSSGStateOptionalBoolReportsUnknownRatherThanFalse) {
    using ce::streamline_runtime_policy::kDLSSGStateDynamicMFGMinVersion;
    using ce::streamline_runtime_policy::ResolveDLSSGStateOptionalBool;
    constexpr char kInvalid = 2;

    // Too old to carry the field: unknown, never "false". A zero here is the
    // game's own memory, not the runtime's answer.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(3, kDLSSGStateDynamicMFGMinVersion, 0, kInvalid), -1);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(3, kDLSSGStateDynamicMFGMinVersion, 1, kInvalid), -1);

    // New enough: the runtime's own value, including its "not written" sentinel.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, 0, kInvalid), 0);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, 1, kInvalid), 1);
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(4, kDLSSGStateDynamicMFGMinVersion, kInvalid, kInvalid), -1);
    // Any non-zero that is not the sentinel is still true.
    EXPECT_EQ(ResolveDLSSGStateOptionalBool(5, kDLSSGStateDynamicMFGMinVersion, 7, kInvalid), 1);
}

TEST(StreamlineRuntimePolicyTest, DLSSGStateMaxFramesAndCompletionFenceAreGatedOnStructVersion) {
    using ce::streamline_runtime_policy::DLSSGStateCarriesCompletionFence;
    using ce::streamline_runtime_policy::DLSSGStateCarriesMaxFramesToGenerate;
    using ce::streamline_runtime_policy::EvaluateViewportRuntimeUpdateFromGetState;
    using ce::streamline_runtime_policy::HasDLSSGStateRuntimeFenceEvidence;
    using ce::streamline_runtime_policy::ResolveDLSSGStateCompletionFence;
    using ce::streamline_runtime_policy::ResolveDLSSGStateCompletionFenceValue;
    using ce::streamline_runtime_policy::ResolveDLSSGStateMaxFramesToGenerate;

    EXPECT_FALSE(DLSSGStateCarriesMaxFramesToGenerate(1));
    EXPECT_TRUE(DLSSGStateCarriesMaxFramesToGenerate(2));
    EXPECT_EQ(ResolveDLSSGStateMaxFramesToGenerate(1, 190u), 0u);
    EXPECT_EQ(ResolveDLSSGStateMaxFramesToGenerate(2, 3u), 3u);

    EXPECT_FALSE(DLSSGStateCarriesCompletionFence(1));
    EXPECT_FALSE(DLSSGStateCarriesCompletionFence(2));
    EXPECT_TRUE(DLSSGStateCarriesCompletionFence(3));

    const auto* stackFence = reinterpret_cast<const void*>(0x4FC89B3C171B6435ULL);
    constexpr uint64_t stackFenceVal = 11865411779754169497ULL;
    EXPECT_EQ(ResolveDLSSGStateCompletionFence(1, const_cast<void*>(stackFence)), nullptr);
    EXPECT_EQ(ResolveDLSSGStateCompletionFenceValue(1, stackFenceVal), 0ull);
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(1, stackFence, stackFenceVal));
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(2, reinterpret_cast<const void*>(0x1), 99ULL));
    EXPECT_FALSE(HasDLSSGStateRuntimeFenceEvidence(3, nullptr, 0ULL));
    EXPECT_TRUE(HasDLSSGStateRuntimeFenceEvidence(3, reinterpret_cast<const void*>(0x1), 0ULL));
    EXPECT_TRUE(HasDLSSGStateRuntimeFenceEvidence(3, nullptr, 4545ULL));

    // A stateVer=1 GetState(options={mode=on}) support poll with stack garbage must not trigger OFF->ON.
    const bool fenceEvidence = HasDLSSGStateRuntimeFenceEvidence(1, stackFence, stackFenceVal);
    const auto eval = EvaluateViewportRuntimeUpdateFromGetState(
        /*callSucceeded=*/true, /*hasOptions=*/true, /*viewportWasActive=*/false, fenceEvidence,
        /*suppressNewActivation=*/false, /*mode=*/1u, /*requestedGeneratedFrames=*/1u,
        ResolveDLSSGStateMaxFramesToGenerate(1, 190u));
    EXPECT_FALSE(eval.update.shouldUpdate);
}

TEST(StreamlineRuntimePolicyTest, PclFeatureQueryStaysEligibleWhenReflexOrHooksRemainWithoutSlPclDll) {
    using ce::streamline_runtime_policy::IsPclFeatureQueryEligible;
    using ce::streamline_runtime_policy::IsPclFeatureResolutionComplete;
    using ce::streamline_runtime_policy::kReflexFeatureQueryUnavailableLimit;

    // Neither sl.pcl.dll nor sl.reflex.dll nor Reflex hooks -> no PCL query needed.
    EXPECT_FALSE(IsPclFeatureQueryEligible(false, false, false));
    EXPECT_TRUE(IsPclFeatureResolutionComplete(IsPclFeatureQueryEligible(false, false, false), false, 0, 0));

    // OptiScaler/wrapper scenario (dargo8): sl.pcl.dll was probed and unloaded while
    // sl.reflex.dll or hooked Reflex feature exports stay active. PCL resolution must
    // still query slGetFeatureFunction(kFeaturePCL, "slPCLSetMarker", ...) and bound retries.
    EXPECT_TRUE(IsPclFeatureQueryEligible(true, false, false));
    EXPECT_TRUE(IsPclFeatureQueryEligible(false, true, false));
    EXPECT_TRUE(IsPclFeatureQueryEligible(false, false, true));
    EXPECT_FALSE(IsPclFeatureResolutionComplete(IsPclFeatureQueryEligible(false, true, false), false, 0, 0));
    EXPECT_TRUE(IsPclFeatureResolutionComplete(IsPclFeatureQueryEligible(false, true, false), true, 0, 0));
    EXPECT_TRUE(IsPclFeatureResolutionComplete(IsPclFeatureQueryEligible(false, true, false), false, 0,
                                               kReflexFeatureQueryUnavailableLimit));
}

}  // namespace
