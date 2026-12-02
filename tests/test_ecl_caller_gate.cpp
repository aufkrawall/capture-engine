#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/d3d12/dx12_overlay_policy/ecl_caller_gate.h"
#include "source_fragment_reader.h"

// Whose ExecuteCommandLists an overlay's return address is (ecl_caller_gate.h). Leaving an overlay's own lists out of
// the game's count matters little; leaving the game's out because an overlay hooks above CE would starve frame
// classification, so that side is what these tests pin.
namespace {
using ce::dx12_overlay_policy::IsOverlayOwnedEclSubmission;
int ceEntry;
int followerEntry;
int nativeMethod;
}  // namespace

TEST(EclCallerGateTest, AnOverlayAboveCeCanForwardTheGamesSubmission) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &followerEntry, &ceEntry, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(false, &followerEntry, &ceEntry, nullptr, false));
}

TEST(EclCallerGateTest, CeAtTheCurrentQueueEntryDistinguishesAnOverlaysOwnLists) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(false, &ceEntry, &ceEntry, nullptr, false));
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, &ceEntry, &ceEntry, nullptr, false));
}

TEST(EclCallerGateTest, DelayedHookInstallationNeedsNoModuleLoadToInvalidateDirectCallerEvidence) {
    const void* liveEntry = &ceEntry;
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(false, liveEntry, &ceEntry, nullptr, false));
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, liveEntry, &ceEntry, nullptr, false));
    // An already-loaded overlay installs its hook after the application's direct call.
    liveEntry = &followerEntry;
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, liveEntry, &ceEntry, nullptr, false));
    // Removing that hook restores CE's proof immediately too.
    liveEntry = &ceEntry;
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, liveEntry, &ceEntry, nullptr, false));
}

TEST(EclCallerGateTest, ADirectCallOnAnotherQueueCannotExcludeTheGamesForwardedLists) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(false, &ceEntry, &ceEntry, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &followerEntry, &ceEntry, nullptr, false));
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, &ceEntry, &ceEntry, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &followerEntry, &ceEntry, nullptr, false));
}

TEST(EclCallerGateTest, MissingEntryEvidenceKeepsTheSubmissionCounted) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, nullptr, &ceEntry, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, nullptr, nullptr, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &followerEntry, nullptr, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, nullptr, &ceEntry, &nativeMethod, false));
}

// The inline hook leaves D3D12Core's method in the slot and patches its entry: an overlay caller on that slot is the
// overlay's own submission while CE's patch is intact (Strange Brigade DX12 + RTSS: comparing the slot only with the
// detour proved nothing and left third-party capture exclusion off, 2026-12-01).
TEST(EclCallerGateTest, CeInlinePatchOnTheNativeMethodInTheSlotProvesAnOverlaysOwnSubmission) {
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, &nativeMethod, &ceEntry, &nativeMethod, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(false, &nativeMethod, &ceEntry, &nativeMethod, false));
}

// Another component re-patched the native entry above CE (no CE-owned entry), or vtable-hooked the slot over the native
// method CE patched: either can be forwarding the game's own call.
TEST(EclCallerGateTest, AForeignPatchAboveCesInlineHookKeepsTheSubmissionCounted) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &nativeMethod, &ceEntry, nullptr, false));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &followerEntry, &ceEntry, &nativeMethod, false));
}

// RTSS injected into a running game hooks the code behind CE's intact entry patch, so the game's own submissions reach
// CE with RTSS as the immediate caller (20261203_000959): a batch holding a list the application created is that
// forward, whichever entry the slot holds.
TEST(EclCallerGateTest, AnOverlayHookedBehindCesEntryForwardingTheApplicationsListsKeepsThemCounted) {
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &nativeMethod, &ceEntry, &nativeMethod, true));
    EXPECT_FALSE(IsOverlayOwnedEclSubmission(true, &ceEntry, &ceEntry, nullptr, true));
    EXPECT_TRUE(IsOverlayOwnedEclSubmission(true, &nativeMethod, &ceEntry, &nativeMethod, false));
}

// The classifier cannot read the caller itself: a helper's return address is the detour (2026-11-04).
TEST(EclCallerGateSourceTest, TheDetourReadsItsOwnReturnAddressForTheClassifier) {
    namespace fs = std::filesystem;
    const std::string ecl = ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / "dx12_hook_ecl.cpp");
    const std::string helper =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_create.cpp");
    ASSERT_FALSE(ecl.empty());
    ASSERT_FALSE(helper.empty());
    EXPECT_NE(ecl.find("IsECLCallerFromThirdPartyOverlay(CE_RETURN_ADDRESS(),"), std::string::npos);
    const size_t classifier = helper.find("bool IsECLCallerFromThirdPartyOverlay(");
    ASSERT_NE(classifier, std::string::npos);
    const size_t end = helper.find("\n}\n", classifier);
    ASSERT_NE(end, std::string::npos);
    EXPECT_EQ(helper.substr(classifier, end - classifier).find("CE_RETURN_ADDRESS()"), std::string::npos);
}
