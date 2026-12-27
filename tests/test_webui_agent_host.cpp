// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The tray side of the agent (llm-wiki/webui.md, slice 1C): the pipe it creates, the accounts that DACL names, the
// decision to admit a connection and the rule that a restart happens at most once per window. Every decision here
// is a function of values the test passes, so no test has to start a process or wait for one.
#include "frontend/agent/agent_host.h"

#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>

#include <gtest/gtest.h>

#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frontend/agent/agent_call_queue.h"
#include "frontend/agent/agent_thumbnail.h"

namespace {

using ce::frontend::agent::AgentAdmission;
using ce::frontend::agent::AgentAdmissionInput;
using ce::frontend::agent::AgentAdmissionName;
using ce::frontend::agent::AgentExitCode;
using ce::frontend::agent::AgentHost;
using ce::frontend::agent::AgentHostOptions;
using ce::frontend::agent::AgentJobLimits;
using ce::frontend::agent::AgentLaunchIdentity;
using ce::frontend::agent::AgentLaunchToken;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentRestartPolicy;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::AgentTokenElevation;
using ce::frontend::agent::BuildAgentPipeName;
using ce::frontend::agent::BuildAgentPipeSddl;
using ce::frontend::agent::CreateAgentPipe;
using ce::frontend::agent::DecideAgentAdmission;
using ce::frontend::agent::DecideAgentElevationAllowed;
using ce::frontend::agent::DecideAgentLaunchIdentity;
using ce::frontend::agent::FormatAgentExitCode;
using ce::frontend::agent::QuoteAgentLaunchArgument;
using ce::frontend::agent::ResolveAgentLaunchIdentity;

const std::string kTraySid = "S-1-5-21-1111-2222-3333-1001";
const std::string kDesktopSid = "S-1-5-21-4444-5555-6666-1002";
const std::string kNonce(32, 'a');

std::string Narrow(const wchar_t* text) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
        return {};
    std::string narrow(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, narrow.data(), length, nullptr, nullptr);
    narrow.resize(static_cast<size_t>(length - 1));
    return narrow;
}

// The SID of the first ACE in a security descriptor, as text, so the test reads the DACL the kernel holds rather
// than the string the test asked for.
std::string SidOfFirstAce(PSECURITY_DESCRIPTOR descriptor) {
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    if (GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) == FALSE || present == FALSE ||
        acl == nullptr)
        return {};
    ACCESS_ALLOWED_ACE* ace = nullptr;
    if (GetAce(acl, 0, reinterpret_cast<LPVOID*>(&ace)) == FALSE || ace == nullptr)
        return {};
    LPWSTR text = nullptr;
    if (ConvertSidToStringSidW(&ace->SidStart, &text) == FALSE || text == nullptr)
        return {};
    const std::string narrow = Narrow(text);
    LocalFree(text);
    return narrow;
}

size_t AceCount(PSECURITY_DESCRIPTOR descriptor) {
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL acl = nullptr;
    if (GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) == FALSE || present == FALSE ||
        acl == nullptr)
        return 0;
    ACL_SIZE_INFORMATION information = {};
    if (GetAclInformation(acl, &information, sizeof(information), AclSizeInformation) == FALSE)
        return 0;
    return information.AceCount;
}

bool MandatoryLabelOf(PSECURITY_DESCRIPTOR descriptor, std::string& sid_out, DWORD& mask_out) {
    sid_out.clear();
    mask_out = 0;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL sacl = nullptr;
    if (GetSecurityDescriptorSacl(descriptor, &present, &sacl, &defaulted) == FALSE || present == FALSE ||
        sacl == nullptr)
        return false;
    SYSTEM_MANDATORY_LABEL_ACE* ace = nullptr;
    if (GetAce(sacl, 0, reinterpret_cast<LPVOID*>(&ace)) == FALSE || ace == nullptr ||
        ace->Header.AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE)
        return false;
    LPWSTR text = nullptr;
    if (ConvertSidToStringSidW(&ace->SidStart, &text) == FALSE || text == nullptr)
        return false;
    sid_out = Narrow(text);
    mask_out = ace->Mask;
    LocalFree(text);
    return true;
}

TEST(WebUiAgentHost, ThePipeNameIsTheAgentsRendezvous) {
    std::wstring name;
    ASSERT_TRUE(BuildAgentPipeName("ab12", name));
    EXPECT_EQ(name, L"\\\\.\\pipe\\CE_WebUiAgent_ab12");
    // The suffix is the instance's randomness, so a malformed one must not produce a pipe name at all.
    EXPECT_FALSE(BuildAgentPipeName("", name));
    EXPECT_FALSE(BuildAgentPipeName("xyz", name));
    EXPECT_FALSE(BuildAgentPipeName("a b", name));
    EXPECT_FALSE(BuildAgentPipeName(std::string(66, 'a'), name));
}

TEST(WebUiAgentHost, AQuotedRootArrivesAsTheFolderTheAgentWillCheck) {
    // The agent reads its launch line with CommandLineToArgvW, so the quoting is checked against that parser rather
    // than against a rule written a second time here. Quoting alone is not enough: a root that ends in a separator -
    // a whole drive - would escape its own closing quote and arrive as "C:" plus a stray quote, which is one root
    // silently gone and every path refused. A run of two separators is what the doubling loop is really for: the
    // parser wants 2n backslashes for n of them, so appending a single one would still split the value.
    const std::wstring folders[] = {L"C:\\Games", L"C:\\Games\\", L"C:\\Games\\\\", L"C:\\Program Files\\My Games",
                                    L"D:\\"};
    for (const std::wstring& folder : folders) {
        const std::wstring command = std::wstring(L"captureengine.exe --root=") + QuoteAgentLaunchArgument(folder);
        std::vector<wchar_t> mutable_command(command.begin(), command.end());
        mutable_command.push_back(L'\0');
        int count = 0;
        wchar_t** argv = CommandLineToArgvW(mutable_command.data(), &count);
        ASSERT_NE(argv, nullptr) << Narrow(folder.c_str());
        ASSERT_EQ(count, 2) << Narrow(folder.c_str());
        EXPECT_EQ(std::wstring(argv[1]), L"--root=" + folder) << Narrow(folder.c_str());
        LocalFree(static_cast<void*>(argv));
    }
}

TEST(WebUiAgentHost, TheDaclNamesTheTrayUserAndTheDesktopUserAndNobodyElse) {
    std::wstring sddl;
    ASSERT_TRUE(BuildAgentPipeSddl(kTraySid, kDesktopSid, sddl));
    EXPECT_EQ(sddl,
              L"D:P(A;;GA;;;S-1-5-21-1111-2222-3333-1001)(A;;GA;;;S-1-5-21-4444-5555-6666-1002)S:(ML;;NW;;;ME)");

    // The ordinary unelevated launch: the tray user is the desktop user, so one ACE is the whole grant.
    ASSERT_TRUE(BuildAgentPipeSddl(kTraySid, kTraySid, sddl));
    EXPECT_EQ(sddl, L"D:P(A;;GA;;;S-1-5-21-1111-2222-3333-1001)S:(ML;;NW;;;ME)");

    ASSERT_TRUE(BuildAgentPipeSddl(kTraySid, "", sddl));
    EXPECT_EQ(sddl, L"D:P(A;;GA;;;S-1-5-21-1111-2222-3333-1001)S:(ML;;NW;;;ME)");

    // A SID is pasted into SDDL text, so anything that could end an ACE or add one is refused, not escaped.
    EXPECT_FALSE(BuildAgentPipeSddl("", "", sddl));
    EXPECT_FALSE(BuildAgentPipeSddl("S-1-5-21-1-2-3-1001)(A;;GA;;;WD", "", sddl));
    EXPECT_FALSE(BuildAgentPipeSddl("S-1-5-21-1-2-3-1001)", "", sddl));
    EXPECT_FALSE(BuildAgentPipeSddl("S-1-5-21-1-2-3-1001;", kDesktopSid, sddl));
    EXPECT_FALSE(BuildAgentPipeSddl("everyone", "", sddl));
    EXPECT_FALSE(BuildAgentPipeSddl(kTraySid, "S-1-5-21-9-9-9-1002(", sddl));
}

// The portable build without the elevation service runs elevated as the same administrator whose Explorer holds the
// unelevated half of that account's split token. That shell token is the agent's token; refusing it left an elevated
// tray with no folder picker, no game discovery and no library at all.
TEST(WebUiAgentHost, AnElevatedTrayStartsTheAgentWithTheShellTokenOfTheSameAccount) {
    const AgentLaunchIdentity same = DecideAgentLaunchIdentity(AgentTokenElevation::SplitElevated, kTraySid,
                                                               AgentTokenElevation::Unelevated, kTraySid);
    EXPECT_EQ(same.token, AgentLaunchToken::Shell) << same.reason;
    EXPECT_EQ(same.tray_sid, kTraySid);
    EXPECT_TRUE(same.desktop_sid.empty()) << "one account needs one ACE";
    EXPECT_STREQ(same.reason, "elevated tray, shell token of the same account");

    // Elevation through another administrator's credentials: the shell's account is the agent's and gets the pipe.
    const AgentLaunchIdentity other = DecideAgentLaunchIdentity(AgentTokenElevation::SplitElevated, kTraySid,
                                                                AgentTokenElevation::Unelevated, kDesktopSid);
    EXPECT_EQ(other.token, AgentLaunchToken::Shell) << other.reason;
    EXPECT_EQ(other.desktop_sid, kDesktopSid);
    EXPECT_STREQ(other.reason, "elevated tray, shell token of another account");

    // Built-in Administrator (no split token) elevated from a standard user's desktop still drops to the shell user.
    const AgentLaunchIdentity builtin_other = DecideAgentLaunchIdentity(AgentTokenElevation::DefaultElevated, kTraySid,
                                                                        AgentTokenElevation::Unelevated, kDesktopSid);
    EXPECT_EQ(builtin_other.token, AgentLaunchToken::Shell) << builtin_other.reason;
    EXPECT_EQ(builtin_other.desktop_sid, kDesktopSid);
    EXPECT_STREQ(builtin_other.reason, "elevated tray, shell token of another account");

    // Alternate account over an elevated desktop shell still drops to the shell's account.
    const AgentLaunchIdentity other_default = DecideAgentLaunchIdentity(
        AgentTokenElevation::DefaultElevated, kTraySid, AgentTokenElevation::DefaultElevated, kDesktopSid);
    EXPECT_EQ(other_default.token, AgentLaunchToken::Shell) << other_default.reason;
    EXPECT_EQ(other_default.desktop_sid, kDesktopSid);
}

// UAC disabled (EnableLUA=0) or built-in Administrator without Admin Approval Mode: Explorer itself holds the exact
// same non-split elevated token as the tray. There is no lower-privilege split token to drop to, and using Own avoids
// depending on Secondary Logon.
TEST(WebUiAgentHost, ADefaultElevatedDesktopShellOfTheSameAccountUsesOwnToken) {
    const AgentLaunchIdentity same = DecideAgentLaunchIdentity(AgentTokenElevation::DefaultElevated, kTraySid,
                                                               AgentTokenElevation::DefaultElevated, kTraySid);
    EXPECT_EQ(same.token, AgentLaunchToken::Own) << same.reason;
    EXPECT_EQ(same.tray_sid, kTraySid);
    EXPECT_TRUE(same.desktop_sid.empty());
    EXPECT_STREQ(same.reason, "elevated desktop shell of the same account (no UAC split token), own token");
}

TEST(WebUiAgentHost, AnElevatedTrayRefusesWhenTheShellCannotBeReadOrIsUacElevated) {
    // No shell token means the only token left is our own elevated one, which invariant 3 forbids.
    const AgentLaunchIdentity unread =
        DecideAgentLaunchIdentity(AgentTokenElevation::SplitElevated, kTraySid, AgentTokenElevation::Unknown, "");
    EXPECT_EQ(unread.token, AgentLaunchToken::Refused);
    EXPECT_NE(std::string(unread.reason).find("the desktop shell's user could not be read"), std::string::npos)
        << unread.reason;

    const AgentLaunchIdentity unread_default =
        DecideAgentLaunchIdentity(AgentTokenElevation::DefaultElevated, kTraySid, AgentTokenElevation::Unknown, "");
    EXPECT_EQ(unread_default.token, AgentLaunchToken::Refused);

    // A desktop shell that is itself UAC split-elevated would hand the agent an elevated UAC token.
    const AgentLaunchIdentity uac_shell = DecideAgentLaunchIdentity(AgentTokenElevation::SplitElevated, kTraySid,
                                                                    AgentTokenElevation::SplitElevated, kTraySid);
    EXPECT_EQ(uac_shell.token, AgentLaunchToken::Refused);
    EXPECT_NE(std::string(uac_shell.reason).find("desktop shell itself is UAC-elevated"), std::string::npos)
        << uac_shell.reason;

    const AgentLaunchIdentity no_self =
        DecideAgentLaunchIdentity(AgentTokenElevation::SplitElevated, "", AgentTokenElevation::Unelevated, kTraySid);
    EXPECT_EQ(no_self.token, AgentLaunchToken::Refused);
    EXPECT_TRUE(no_self.tray_sid.empty());
    EXPECT_EQ(DecideAgentLaunchIdentity(AgentTokenElevation::Unknown, kTraySid, AgentTokenElevation::Unelevated, kTraySid)
                  .token,
              AgentLaunchToken::Refused);
    EXPECT_EQ(DecideAgentLaunchIdentity(AgentTokenElevation::Unelevated, "", AgentTokenElevation::Unknown, "").token,
              AgentLaunchToken::Refused);
}

TEST(WebUiAgentHost, AnUnelevatedTrayStartsTheAgentWithItsOwnToken) {
    // Whether the shell could be read does not matter: our own token is already the desk user's.
    for (const std::string& shell : {kTraySid, std::string(), kDesktopSid}) {
        const AgentLaunchIdentity identity = DecideAgentLaunchIdentity(
            AgentTokenElevation::Unelevated, kTraySid,
            shell.empty() ? AgentTokenElevation::Unknown : AgentTokenElevation::Unelevated, shell);
        EXPECT_EQ(identity.token, AgentLaunchToken::Own) << shell;
        EXPECT_EQ(identity.tray_sid, kTraySid);
        EXPECT_EQ(identity.desktop_sid, shell == kDesktopSid ? kDesktopSid : std::string()) << shell;
    }
}

TEST(WebUiAgentHost, TheAgentAdmitsUnelevatedAndSameAccountNonSplitDesktopTokensOnly) {
    // Unelevated is always allowed, even if the desktop shell could not be queried.
    EXPECT_TRUE(DecideAgentElevationAllowed(AgentTokenElevation::Unelevated, kTraySid, AgentTokenElevation::Unknown, ""));
    EXPECT_TRUE(DecideAgentElevationAllowed(AgentTokenElevation::Unelevated, kTraySid,
                                            AgentTokenElevation::Unelevated, kDesktopSid));

    // UAC disabled / built-in Administrator: allowed only when Explorer is the exact same account with the same
    // non-split elevated token.
    EXPECT_TRUE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, kTraySid,
                                            AgentTokenElevation::DefaultElevated, kTraySid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, kTraySid,
                                             AgentTokenElevation::Unelevated, kTraySid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, kTraySid,
                                             AgentTokenElevation::Unelevated, kDesktopSid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, kTraySid,
                                             AgentTokenElevation::DefaultElevated, kDesktopSid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, kTraySid,
                                             AgentTokenElevation::Unknown, ""));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::DefaultElevated, "",
                                             AgentTokenElevation::DefaultElevated, ""));

    // A UAC split-elevated token (TokenElevationTypeFull) is never allowed under any shell state.
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::SplitElevated, kTraySid,
                                             AgentTokenElevation::Unelevated, kTraySid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::SplitElevated, kTraySid,
                                             AgentTokenElevation::SplitElevated, kTraySid));
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::SplitElevated, kTraySid,
                                             AgentTokenElevation::DefaultElevated, kTraySid));

    // Unknown elevation fails closed.
    EXPECT_FALSE(DecideAgentElevationAllowed(AgentTokenElevation::Unknown, kTraySid,
                                             AgentTokenElevation::Unelevated, kTraySid));
}

TEST(WebUiAgentHost, ExitCodeFormattingDistinguishesAgentCodesAndCrashStatus) {
    EXPECT_EQ(FormatAgentExitCode(static_cast<DWORD>(AgentExitCode::Elevated)), "7 (started elevated)");
    EXPECT_EQ(FormatAgentExitCode(static_cast<DWORD>(AgentExitCode::PipeUnavailable)), "3 (pipe unavailable)");
    EXPECT_EQ(FormatAgentExitCode(0xC0000142u), "0xc0000142 (unknown)");
}

TEST(WebUiAgentHost, AdmissionChecksTheNonceBeforeAnythingElse) {
    AgentAdmissionInput input;
    input.expected_nonce_hex = kNonce;
    input.received_nonce_hex = kNonce;
    input.expected_process_id = 100;
    input.client_process_id = 100;
    input.expected_image = L"C:\\Program Files\\Capture Engine\\captureengine.exe";
    input.client_image = L"C:\\Program Files\\Capture Engine\\captureengine.exe";
    ASSERT_EQ(DecideAgentAdmission(input), AgentAdmission::Accepted);

    // A wrong nonce wins over a wrong image and over an unreadable pid: it is the first thing proven.
    AgentAdmissionInput wrong_nonce = input;
    wrong_nonce.received_nonce_hex = std::string(32, 'b');
    wrong_nonce.client_image = L"C:\\Windows\\System32\\notepad.exe";
    wrong_nonce.client_process_id = 0;
    EXPECT_EQ(DecideAgentAdmission(wrong_nonce), AgentAdmission::NonceMismatch);

    // Not hex at all, and a nonce of the wrong length, are both "not the nonce".
    AgentAdmissionInput not_hex = input;
    not_hex.received_nonce_hex = std::string(32, 'z');
    EXPECT_EQ(DecideAgentAdmission(not_hex), AgentAdmission::NonceMismatch);
    AgentAdmissionInput short_nonce = input;
    short_nonce.received_nonce_hex = "aa";
    EXPECT_EQ(DecideAgentAdmission(short_nonce), AgentAdmission::NonceMismatch);
    AgentAdmissionInput empty_nonce = input;
    empty_nonce.received_nonce_hex.clear();
    EXPECT_EQ(DecideAgentAdmission(empty_nonce), AgentAdmission::NonceMismatch);

    // With the nonce right, the pipe has to name its client, and that client has to be the process we started.
    AgentAdmissionInput no_pid = input;
    no_pid.client_process_id = 0;
    EXPECT_EQ(DecideAgentAdmission(no_pid), AgentAdmission::NoClientProcess);
    AgentAdmissionInput other_pid = input;
    other_pid.client_process_id = 101;
    EXPECT_EQ(DecideAgentAdmission(other_pid), AgentAdmission::ProcessMismatch);
    // An unrecorded pid leaves the image check as the proof.
    AgentAdmissionInput no_expected_pid = input;
    no_expected_pid.expected_process_id = 0;
    EXPECT_EQ(DecideAgentAdmission(no_expected_pid), AgentAdmission::Accepted);

    AgentAdmissionInput other_image = input;
    other_image.client_image = L"C:\\Windows\\System32\\cmd.exe";
    EXPECT_EQ(DecideAgentAdmission(other_image), AgentAdmission::ImageMismatch);
    AgentAdmissionInput unreadable_image = input;
    unreadable_image.client_image.clear();
    EXPECT_EQ(DecideAgentAdmission(unreadable_image), AgentAdmission::ImageMismatch);
    // Windows compares two paths of one image ordinally and without case.
    AgentAdmissionInput other_case = input;
    other_case.client_image = L"c:\\program files\\capture engine\\CAPTUREENGINE.EXE";
    EXPECT_EQ(DecideAgentAdmission(other_case), AgentAdmission::Accepted);

    EXPECT_STREQ(AgentAdmissionName(AgentAdmission::NonceMismatch), "nonce mismatch");
}

// The job's three flags are the whole lifetime policy, and one of them is the launch op's correctness: a job is
// inherited by its children, so without SILENT_BREAKAWAY_OK a program the agent starts would be killed with the tray
// and capped at the agent's own 1 GiB commit limit.
TEST(WebUiAgentHost, TheAgentJobKeepsItsLifetimeRulesAndLetsALaunchedProgramOut) {
    const JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = AgentJobLimits();
    EXPECT_NE(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE, 0u)
        << "a tray crash must take the agent with it";
    EXPECT_NE(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_PROCESS_MEMORY, 0u)
        << "the page can ask the agent to read a file of any size";
    EXPECT_NE(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK, 0u)
        << "a launched game must not inherit this job";
    EXPECT_EQ(limits.ProcessMemoryLimit, static_cast<SIZE_T>(1) << 30);
}

TEST(WebUiAgentHost, ALostAgentIsReplacedAtOnceAndACrashLoopIsNot) {
    // Revert: an agent lost five seconds after its start stayed away for five more, and the Games page refused to add a
    // game meanwhile (a 0.1.7169 session: lost at 33.2 s, "choose/no_agent" at 35.2 s, replaced at 38.4 s).
    AgentRestartPolicy policy;  // the default window: ten seconds
    EXPECT_TRUE(policy.MayRestart(0));
    policy.NoteRestart(0);
    EXPECT_TRUE(policy.MayRestart(1)) << "one lost agent is no crash loop";
    policy.NoteRestart(1);
    EXPECT_FALSE(policy.MayRestart(1));
    EXPECT_FALSE(policy.MayRestart(9999));
    EXPECT_TRUE(policy.MayRestart(10000));
    policy.NoteRestart(10000);
    EXPECT_FALSE(policy.MayRestart(10000)) << "never more than two in any ten seconds";
    EXPECT_TRUE(policy.MayRestart(10001));
    policy.NoteRestart(12000);
    // A clock that went backwards must not read as "long ago".
    EXPECT_FALSE(policy.MayRestart(5));
    EXPECT_EQ(policy.last_restart_ms(), 12000);
}

TEST(WebUiAgentHost, AnOpThatMayWaitForADriveIsNotTakenForAStuckAgent) {
    using ce::frontend::agent::AgentCallBudgetMs;
    using ce::frontend::agent::kAgentCallTimeoutMs;
    for (const AgentOp op : {AgentOp::OpenForRead, AgentOp::ListFolder, AgentOp::Rename, AgentOp::Recycle,
                             AgentOp::Thumbnail, AgentOp::ProbeMedia, AgentOp::FindGameExecutable})
        EXPECT_GE(AgentCallBudgetMs(op, kAgentCallTimeoutMs), 15000) << static_cast<int>(op);
    EXPECT_GE(AgentCallBudgetMs(AgentOp::PickFolder, kAgentCallTimeoutMs), 300000) << "a person is choosing";
    EXPECT_EQ(AgentCallBudgetMs(AgentOp::ListWindows, kAgentCallTimeoutMs), kAgentCallTimeoutMs);
    EXPECT_EQ(AgentCallBudgetMs(AgentOp::PickFolder, 50), 50) << "a test's short timeout is kept";
    // A picture is asked for with a wait of its own, far inside the time after which the agent counts as stuck.
    EXPECT_LT(ce::frontend::agent::kThumbnailAnswerWait.count() * 5,
              AgentCallBudgetMs(AgentOp::Thumbnail, kAgentCallTimeoutMs));
}

TEST(WebUiAgentHost, CallsTakeTheirTurnInTheOrderTheyCame) {
    // Revert: with a mutex alone, the thread that collects a slow picture took it again before a waiting one woke up.
    ce::frontend::agent::AgentCallQueue queue;
    std::mutex order_mutex;
    std::vector<int> order;
    const auto call = [&](int name) {
        const ce::frontend::agent::AgentCallQueue::Turn turn(queue);
        std::lock_guard<std::mutex> lock(order_mutex);
        order.push_back(name);
    };
    const auto queued = [&queue](uint64_t count) {
        while (queue.size() < count)
            std::this_thread::yield();
    };
    std::thread first;
    std::thread second;
    std::thread again;
    {
        const ce::frontend::agent::AgentCallQueue::Turn turn(queue);
        first = std::thread(call, 1);
        queued(2);
        second = std::thread(call, 2);
        queued(3);
        again = std::thread(call, 3);
        queued(4);
        EXPECT_TRUE(order.empty());
    }
    first.join();
    second.join();
    again.join();
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
    EXPECT_EQ(queue.size(), 0u);
}

TEST(WebUiAgentHost, ThePipeIsCreatedOnceAndItsDaclIsTheOneAskedFor) {
    const AgentLaunchIdentity identity = ResolveAgentLaunchIdentity();
    ASSERT_FALSE(identity.tray_sid.empty()) << identity.reason;
    const std::wstring tray_sid(identity.tray_sid.begin(), identity.tray_sid.end());
    std::wstring sddl;
    ASSERT_TRUE(BuildAgentPipeSddl(identity.tray_sid, "", sddl));

    // The suffix carries this process's id so a parallel run cannot own the same name.
    std::wstring name;
    ASSERT_TRUE(BuildAgentPipeName("0123456789abcdef" + std::to_string(GetCurrentProcessId()), name));
    std::string error;
    HANDLE pipe = CreateAgentPipe(name, sddl, error);
    ASSERT_NE(pipe, nullptr) << error;

    // The DACL the kernel holds is the one the SDDL described: one ACE, for this process's own user,
    // and the mandatory label is Medium No-Write-Up so a medium-IL agent can always connect to a high-IL tray's pipe.
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ASSERT_EQ(GetSecurityInfo(pipe, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, nullptr,
                              nullptr, nullptr, nullptr, &descriptor),
              static_cast<DWORD>(ERROR_SUCCESS));
    ASSERT_NE(descriptor, nullptr);
    EXPECT_EQ(AceCount(descriptor), 1u);
    EXPECT_EQ(SidOfFirstAce(descriptor), Narrow(tray_sid.c_str()));
    std::string label_sid;
    DWORD label_mask = 0;
    ASSERT_TRUE(MandatoryLabelOf(descriptor, label_sid, label_mask));
    EXPECT_EQ(label_sid, "S-1-16-8192");
    EXPECT_EQ(label_mask, static_cast<DWORD>(SYSTEM_MANDATORY_LABEL_NO_WRITE_UP));
    LocalFree(descriptor);

    // FILE_FLAG_FIRST_PIPE_INSTANCE: a second creator of the same name is refused instead of joining it.
    std::string second_error;
    HANDLE second = CreateAgentPipe(name, sddl, second_error);
    EXPECT_EQ(second, nullptr);
    EXPECT_FALSE(second_error.empty());

    CloseHandle(pipe);
    // Once the first instance is gone the name is free again, which is what a restart relies on.
    std::string third_error;
    HANDLE third = CreateAgentPipe(name, sddl, third_error);
    ASSERT_NE(third, nullptr) << third_error;
    CloseHandle(third);
}

TEST(WebUiAgentHost, APipeWithoutANameIsRefused) {
    std::string error;
    EXPECT_EQ(CreateAgentPipe(std::wstring(), L"D:P(A;;GA;;;S-1-5-21-1-2-3-1001)", error), nullptr);
    EXPECT_FALSE(error.empty());
}

TEST(WebUiAgentHost, AHostThatWasNeverStartedAnswersUnavailableInsteadOfLaunching) {
    std::vector<std::string> lines;
    AgentHostOptions options;
    options.now_ms = [] { return static_cast<int64_t>(0); };
    options.log = [&lines](int32_t, const std::string& line) { lines.push_back(line); };
    AgentHost host(options);
    EXPECT_FALSE(host.running());
    const auto reply = host.Call(ce::frontend::agent::MakeAgentRequest(AgentOp::OpenForRead, 11));
    EXPECT_EQ(reply.status, AgentStatus::Unavailable);
    EXPECT_EQ(reply.request_id, 11u);
    ASSERT_FALSE(reply.strings.empty());
    // Nothing may have been started: a route must not be a process launch.
    for (const std::string& line : lines)
        EXPECT_EQ(line.find("started pid"), std::string::npos) << line;
}

}  // namespace
