#include <gtest/gtest.h>

#include "mediaengine/audio/process_tree_selection.h"
#include "common/ipc/process_loopback_selector_validation.h"
#include "common/ipc/process_loopback_selector_transport.h"

namespace policy = ce::process_loopback;

TEST(ProcessTreeSelectionTest, SelectorPolicyRoundTripsBeyondCommandLineLimitAndRejectsTruncation) {
    std::vector<WhitelistEntry> entries;
    for (int index = 0; index < 1600; ++index) {
        WhitelistEntry entry;
        entry.pattern = "installation-" + std::to_string(index) + "\\game.exe";
        entry.mode = index % 2 ? MatchMode::kTitleExecutable : MatchMode::kExact;
        entries.push_back(std::move(entry));
    }
    std::vector<uint8_t> encoded;
    ASSERT_TRUE(policy::EncodeSelectorPolicy(entries, encoded));
    ASSERT_GT(encoded.size(), 32767u);
    std::vector<WhitelistEntry> decoded;
    ASSERT_TRUE(policy::DecodeSelectorPolicy(encoded, decoded));
    EXPECT_EQ(decoded, entries);
    encoded.pop_back();
    EXPECT_FALSE(policy::DecodeSelectorPolicy(encoded, decoded));
    EXPECT_TRUE(decoded.empty());
}

TEST(ProcessTreeSelectionTest, SelectorPolicyRejectsInvalidModeAndMalformedUtf8) {
    WhitelistEntry entry;
    entry.pattern = "game.exe";
    std::vector<uint8_t> encoded;
    ASSERT_TRUE(policy::EncodeSelectorPolicy({entry}, encoded));
    std::vector<WhitelistEntry> decoded;
    encoded[12] = 2;
    EXPECT_FALSE(policy::DecodeSelectorPolicy(encoded, decoded));
    encoded[12] = 0;
    encoded[13] = 0xff;
    EXPECT_FALSE(policy::DecodeSelectorPolicy(encoded, decoded));
}

TEST(ProcessTreeSelectionTest, MoreSpecificProfileExcludesTheSameProcessFromTheGenericAudioSource) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {100, 4, "game.exe", R"(D:\Games\Modded\game.exe)"},
        {200, 4, "game.exe", R"(D:\Games\Default\game.exe)"},
    };
    WhitelistEntry exclusion;
    exclusion.pattern = R"(Modded\game.exe)";
    const auto generic = policy::SelectProcessTreeRootByName(processes, "game.exe", {exclusion});
    const auto modded = policy::SelectProcessTreeRootByName(processes, exclusion.pattern);
    EXPECT_EQ(generic.selectedProcessId, 200u);
    EXPECT_EQ(generic.excludedProcessCount, 1u);
    EXPECT_EQ(generic.excludedTreeOverlapCount, 0u);
    EXPECT_EQ(generic.unresolvedPathProcessCount, 0u);
    EXPECT_EQ(modded.selectedProcessId, 100u);

    const std::vector<policy::ProcessTreeEntry> unknown{{100, 4, "game.exe", {}}};
    const auto unresolved = policy::SelectProcessTreeRootByName(unknown, "game.exe", {exclusion});
    EXPECT_EQ(unresolved.selectedProcessId, 0u);
    EXPECT_EQ(unresolved.unresolvedPathProcessCount, 1u);
    EXPECT_EQ(unresolved.firstUnresolvedPathProcessId, 100u);

    const auto unresolvedPathTarget = policy::SelectProcessTreeRootByName(unknown, R"(Modded\game.exe)");
    EXPECT_EQ(unresolvedPathTarget.selectedProcessId, 0u);
    EXPECT_EQ(unresolvedPathTarget.unresolvedPathProcessCount, 1u);
    EXPECT_EQ(unresolvedPathTarget.firstUnresolvedPathProcessId, 100u);
}

TEST(ProcessTreeSelectionTest, MoreSpecificProfileExcludesOverlappingParentAndChildTrees) {
    const std::vector<policy::ProcessTreeEntry> moddedOnly = {
        {4, 0, "explorer.exe", R"(C:\Windows\explorer.exe)"},
        {100, 4, "game.exe", R"(D:\Games\Modded\game.exe)"},
        {101, 100, "game.exe", R"(D:\Games\Modded\Binaries\Win64\game.exe)"},
        {102, 100, "game.exe", R"(D:\Games\Modded\Audio\game.exe)"},
    };

    WhitelistEntry parentExclusion;
    parentExclusion.pattern = R"(Modded\game.exe)";
    const auto excludedByParent = policy::SelectProcessTreeRootByName(moddedOnly, "game.exe", {parentExclusion});
    EXPECT_EQ(excludedByParent.selectedProcessId, 0u);
    EXPECT_EQ(excludedByParent.excludedProcessCount, 1u);
    EXPECT_EQ(excludedByParent.excludedTreeOverlapCount, 2u);

    WhitelistEntry childExclusion;
    childExclusion.pattern = R"(Modded\Binaries\Win64\game.exe)";
    const auto excludedByChild = policy::SelectProcessTreeRootByName(moddedOnly, "game.exe", {childExclusion});
    EXPECT_EQ(excludedByChild.selectedProcessId, 0u);
    EXPECT_EQ(excludedByChild.excludedProcessCount, 1u);
    EXPECT_EQ(excludedByChild.excludedTreeOverlapCount, 2u);

    std::vector<policy::ProcessTreeEntry> withDefaultTree = moddedOnly;
    withDefaultTree.push_back({200, 4, "game.exe", R"(D:\Games\Default\game.exe)"});
    withDefaultTree.push_back({201, 200, "game.exe", R"(D:\Games\Default\Binaries\Win64\game.exe)"});

    const auto defaultWhenParentExcluded =
        policy::SelectProcessTreeRootByName(withDefaultTree, "game.exe", {parentExclusion});
    EXPECT_EQ(defaultWhenParentExcluded.selectedProcessId, 200u);
    EXPECT_EQ(defaultWhenParentExcluded.selectedTreeSize, 2u);

    const auto defaultWhenChildExcluded =
        policy::SelectProcessTreeRootByName(withDefaultTree, "game.exe", {childExclusion});
    EXPECT_EQ(defaultWhenChildExcluded.selectedProcessId, 200u);
    EXPECT_EQ(defaultWhenChildExcluded.selectedTreeSize, 2u);
}

TEST(ProcessTreeSelectionTest, WorkerAcceptsPathSelectorsAndRejectsInvalidArguments) {
    for (const wchar_t* selector : {L"game.exe", LR"(Modded\game.exe)", LR"(C:\Games\game.exe)",
                                    LR"(\\?\C:\Games\game.exe)", LR"(\\server\share\game.exe)"})
        EXPECT_TRUE(policy::IsValidWorkerProcessSelector(selector));
    for (const wchar_t* selector : {L"", L".", L"..", LR"(C:game.exe)", LR"(C:\Games\)",
                                    LR"(C:\Games\*.exe)", L"game.exe:stream", L"game|other.exe"})
        EXPECT_FALSE(policy::IsValidWorkerProcessSelector(selector));
    std::wstring_view selector;
    bool exact = false;
    EXPECT_TRUE(policy::DecodeWorkerExclusion(LR"(EModded\game.exe)", selector, exact));
    EXPECT_TRUE(exact);
    EXPECT_EQ(selector, LR"(Modded\game.exe)");
    EXPECT_TRUE(policy::DecodeWorkerExclusion(L"Cgame", selector, exact));
    EXPECT_FALSE(exact);
    EXPECT_FALSE(policy::DecodeWorkerExclusion(L"Xgame.exe", selector, exact));
    EXPECT_FALSE(policy::DecodeWorkerExclusion(L"E", selector, exact));
}

TEST(ProcessTreeSelectionTest, SelectsSameNameTreeRootInsteadOfFirstEnumeratedChild) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {2116, 7000, "Brave.exe"}, {5264, 20928, "brave.EXE"}, {7000, 20928, "BRAVE.exe"},
        {20928, 400, "Brave.exe"}, {400, 4, "explorer.exe"},
    };

    const auto selection = policy::SelectProcessTreeRootByName(processes, "brave.exe");

    EXPECT_EQ(selection.firstMatchProcessId, 2116u);
    EXPECT_EQ(selection.selectedProcessId, 20928u);
    EXPECT_EQ(selection.selectedParentProcessId, 400u);
    EXPECT_EQ(selection.matchingProcessCount, 4u);
    EXPECT_EQ(selection.rootCandidateCount, 1u);
    EXPECT_EQ(selection.selectedTreeSize, 4u);
    EXPECT_EQ(selection.selectedProcessTreeSize, 4u);
}

TEST(ProcessTreeSelectionTest, SelectsLargestIndependentSameNameTreeDeterministically) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {100, 4, "browser.exe"},   {101, 100, "browser.exe"}, {200, 4, "browser.exe"},
        {201, 200, "browser.exe"}, {202, 200, "browser.exe"}, {4, 0, "System"},
    };

    const auto selection = policy::SelectProcessTreeRootByName(processes, "Browser.exe");

    EXPECT_EQ(selection.selectedProcessId, 200u);
    EXPECT_EQ(selection.matchingProcessCount, 5u);
    EXPECT_EQ(selection.rootCandidateCount, 2u);
    EXPECT_EQ(selection.selectedTreeSize, 3u);
    EXPECT_EQ(selection.selectedProcessTreeSize, 3u);
}

TEST(ProcessTreeSelectionTest, PathSelectorChoosesOnlyTheMatchingSameNameTree) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {100, 4, "game.exe", R"(C:\Games\Stable\game.exe)"},   {101, 100, "game.exe", R"(C:\Games\Stable\game.exe)"},
        {200, 4, "game.exe", R"(D:\Games\Modded\game.exe)"},   {201, 200, "game.exe", R"(D:\Games\Modded\game.exe)"},
        {202, 200, "game.exe", R"(D:\Games\Modded\game.exe)"},
    };

    const auto stable = policy::SelectProcessTreeRootByName(processes, R"(Stable\game.exe)");
    EXPECT_EQ(stable.selectedProcessId, 100u);
    EXPECT_EQ(stable.selectedProcessTreeSize, 2u);

    const auto modded = policy::SelectProcessTreeRootByName(processes, R"(D:\Games\Modded\game.exe)");
    EXPECT_EQ(modded.selectedProcessId, 200u);
    EXPECT_EQ(modded.selectedProcessTreeSize, 3u);
}

TEST(ProcessTreeSelectionTest, SelectedProcessTreeIncludesDifferentlyNamedDescendants) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {500, 4, "browser.exe"},      {501, 500, "browser.exe"}, {502, 500, "audio-helper.exe"},
        {503, 502, "codec-host.exe"}, {4, 0, "explorer.exe"},
    };

    const auto selection = policy::SelectProcessTreeRootByName(processes, "browser.exe");

    EXPECT_EQ(selection.selectedProcessId, 500u);
    EXPECT_EQ(selection.selectedTreeSize, 2u);
    EXPECT_EQ(selection.selectedProcessTreeSize, 4u);
}

TEST(ProcessTreeSelectionTest, HandlesMissingParentsCyclesAndNoMatch) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {300, 301, "app.exe"},
        {301, 300, "app.exe"},
        {400, 999, "app.exe"},
    };

    const auto selection = policy::SelectProcessTreeRootByName(processes, "app.exe");
    EXPECT_NE(selection.selectedProcessId, 0u);
    EXPECT_EQ(selection.matchingProcessCount, 3u);

    const auto absent = policy::SelectProcessTreeRootByName(processes, "missing.exe");
    EXPECT_EQ(absent.selectedProcessId, 0u);
    EXPECT_EQ(absent.matchingProcessCount, 0u);
}

TEST(ProcessTreeSelectionTest, MatchesOnlyTheSelectedRootAndItsDescendants) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {500, 4, "browser.exe"},   {501, 500, "audio-helper.exe"}, {502, 501, "codec-host.exe"},
        {600, 4, "other.exe"},     {601, 600, "other-audio.exe"},  {700, 701, "cycle-a.exe"},
        {701, 700, "cycle-b.exe"},
    };

    EXPECT_TRUE(policy::ProcessBelongsToTree(processes, 500, 500));
    EXPECT_TRUE(policy::ProcessBelongsToTree(processes, 501, 500));
    EXPECT_TRUE(policy::ProcessBelongsToTree(processes, 502, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree(processes, 600, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree(processes, 601, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree(processes, 700, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree(processes, 0, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree(processes, 500, 0));
    EXPECT_TRUE(policy::ProcessBelongsToTree({}, 500, 500));
    EXPECT_FALSE(policy::ProcessBelongsToTree({}, 501, 500));
}

TEST(ProcessTreeSelectionTest, RecyclesForNewTargetSessionWhenActivationWasUnqualifiedOrHadNoTargetSession) {
    const std::vector<policy::ProcessTreeEntry> processes = {
        {500, 4, "browser.exe"},
        {501, 500, "audio-helper.exe"},
        {600, 4, "other.exe"},
    };

    EXPECT_TRUE(policy::ShouldRecycleCaptureForSessionCreation(processes, false, true, 500, 501, 7, 8));
    EXPECT_TRUE(policy::ShouldRecycleCaptureForSessionCreation(processes, false, false, 500, 500, 7, 8));
    EXPECT_TRUE(policy::ShouldRecycleCaptureForSessionCreation(processes, true, false, 500, 501, 7, 8));
    EXPECT_FALSE(policy::ShouldRecycleCaptureForSessionCreation(processes, true, true, 500, 501, 7, 8));
    EXPECT_FALSE(policy::ShouldRecycleCaptureForSessionCreation(processes, false, false, 500, 501, 7, 7));
    EXPECT_FALSE(policy::ShouldRecycleCaptureForSessionCreation(processes, false, false, 500, 501, 8, 7));
    EXPECT_FALSE(policy::ShouldRecycleCaptureForSessionCreation(processes, false, false, 500, 600, 7, 8));
}

TEST(ProcessTreeSelectionTest, ProcessLivenessProbeHandlesAccessDeniedViaActiveSnapshotFallback) {
    using Status = policy::ProcessLivenessStatus;

    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(0, true, true, 0, true, true), Status::Exited);
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, true, true, 0, false, false), Status::Alive);
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, true, false, 0, false, false), Status::Exited);
    // ERROR_INVALID_PARAMETER (87): process does not exist.
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, false, false, 87u, true, true), Status::Exited);
    // ERROR_ACCESS_DENIED (5): elevated/restricted target confirmed active in Toolhelp32 snapshot.
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, false, false, policy::kWinErrorAccessDenied, true, true),
              Status::AliveAccessDeniedFallback);
    // ERROR_ACCESS_DENIED (5) but absent or zero-thread zombie in snapshot: genuinely exited.
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, false, false, policy::kWinErrorAccessDenied, true, false),
              Status::Exited);
    // ERROR_ACCESS_DENIED (5) with snapshot failure: fail open so a transient snapshot error cannot kill capture.
    EXPECT_EQ(policy::EvaluateProcessLivenessProbe(4136, false, false, policy::kWinErrorAccessDenied, false, false),
              Status::AliveAccessDeniedFallback);
}
