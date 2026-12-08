// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The launch half of web UI slice 1C item 5 (llm-wiki/webui.md): the desktop-user agent's launch body over a temporary
// folder with the process creation injected, the tray's decision about who performs a launch, and the launch route's
// answers. Nothing here starts a program, opens a socket or sleeps.
#include "frontend/agent/agent_launch.h"

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_launch.h"
#include "frontend/webui/webui_server.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentCodecErrorName;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentLaunch;
using ce::frontend::agent::AgentLaunchOptions;
using ce::frontend::agent::AgentLaunchPlan;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentService;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::EncodeAgentFrame;
using ce::frontend::agent::FakeAgent;
using ce::frontend::agent::NoAgentLink;
using ce::frontend::agent::SplitLaunchCommandLine;
using ce::frontend::agent::WideToUtf8;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::CommandOutcome;
using ce::frontend::webui::CommandResult;
using ce::frontend::webui::LaunchOptions;
using ce::frontend::webui::LaunchTarget;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::TrayIntegrity;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

AgentFrame LaunchRequest(int64_t flags, std::string command_line) {
    AgentFrame frame;
    frame.request_id = 21;
    frame.op = AgentOp::Launch;
    frame.status = AgentStatus::Ok;
    frame.fields.push_back(flags);
    frame.strings.push_back(std::move(command_line));
    return frame;
}

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    WideToUtf8(path.wstring(), text);
    return text;
}

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = ::WriteFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(handle);
    return ok != FALSE && written == bytes.size();
}

// The reply must be a frame the agent can actually send: this catches a body that built a reply its own op table
// refuses, which the project has paid for once already (webui.md, "the desktop-user agent").
void ExpectEncodable(const AgentFrame& reply) {
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

void ExpectOk(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    ExpectEncodable(reply);
}

void ExpectRefused(const AgentFrame& reply, std::string_view sentence_part = {}) {
    EXPECT_EQ(reply.status, AgentStatus::Refused);
    ASSERT_EQ(reply.strings.size(), 1u);
    ASSERT_TRUE(reply.fields.empty()) << "a refusal carries no fields";
    EXPECT_FALSE(reply.strings[0].empty());
    if (!sentence_part.empty())
        EXPECT_NE(reply.strings[0].find(sentence_part), std::string::npos) << reply.strings[0];
    ExpectEncodable(reply);
}

// Turns the empty folder `path` into a junction to `target`, which needs no privilege: a launch must refuse a link as
// its final element whichever way it points, and the rule has to hold for junctions, not only for symbolic links.
bool MakeJunction(const std::filesystem::path& path, const std::filesystem::path& target, DWORD* error = nullptr) {
    struct MountPoint {
        DWORD tag;
        WORD length, reserved, substituteOffset, substituteLength, printOffset, printLength;
        wchar_t names[1];
    };
    static_assert(offsetof(MountPoint, names) == 16, "a mount point's PathBuffer follows its four lengths");
    const std::wstring printName = target.wstring();
    const std::wstring substitute = L"\\??\\" + printName;
    const size_t bytes = offsetof(MountPoint, names) + (substitute.size() + printName.size() + 2) * sizeof(wchar_t);
    std::vector<uint64_t> storage((bytes + 7) / 8);
    auto* point = reinterpret_cast<MountPoint*>(storage.data());
    point->tag = IO_REPARSE_TAG_MOUNT_POINT;
    point->length = static_cast<WORD>(bytes - 8);
    point->substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    point->printOffset = static_cast<WORD>(point->substituteLength + sizeof(wchar_t));
    point->printLength = static_cast<WORD>(printName.size() * sizeof(wchar_t));
    std::memcpy(point->names, substitute.c_str(), point->substituteLength + sizeof(wchar_t));
    std::memcpy(reinterpret_cast<BYTE*>(point->names) + point->printOffset, printName.c_str(),
                point->printLength + sizeof(wchar_t));
    const HANDLE directory = CreateFileW(path.c_str(), GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (directory == INVALID_HANDLE_VALUE) {
        if (error)
            *error = GetLastError();
        return false;
    }
    DWORD written = 0;
    const BOOL linked = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, point, static_cast<DWORD>(bytes), nullptr,
                                        0, &written, nullptr);
    if (error)
        *error = linked != FALSE ? ERROR_SUCCESS : GetLastError();
    CloseHandle(directory);
    return linked != FALSE;
}

// The temporary tree one launch body test starts from: a program with a space in its name, a folder, and a junction.
// Every expectation is built from the canonical spelling the platform reports, because %TEMP% may itself be reached
// through a short name or a link and a test that compared the tree's own spelling would be checking the machine.
class AgentLaunchTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("agent_launch." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        ASSERT_TRUE(std::filesystem::create_directories(base_ / "folder"));
        // FSCTL_SET_REPARSE_POINT converts an empty directory in place, so the link's own folder has to exist first.
        ASSERT_TRUE(std::filesystem::create_directories(base_ / "linked"));
        // Not a program, and never executed: the body reads the file's attributes and hands the path on, and the start
        // step is a double in every test here.
        ASSERT_TRUE(WriteBytes(base_ / "game.exe", "not a real program"));
        ASSERT_TRUE(WriteBytes(base_ / "my game.exe", "not a real program"));
        DWORD junction_error = ERROR_SUCCESS;
        ASSERT_TRUE(MakeJunction(base_ / "linked", base_ / "folder", &junction_error))
            << "the junction could not be made (Win32 error " << junction_error << ")";
        canonical_base_ = CanonicalInTest(base_);
        ASSERT_FALSE(canonical_base_.empty());
        // The canonical spelling of the program the body starts, computed here rather than through the code under test.
        canonical_game_ = CanonicalInTest(base_ / "game.exe");
        ASSERT_FALSE(canonical_game_.empty());
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    std::unique_ptr<AgentLaunch> MakeBody() {
        AgentLaunchOptions options;
        options.start = [this](AgentLaunchPlan& plan, uint32_t& process_id, std::string& why) {
            plans.push_back(plan);
            if (!start_result) {
                why = start_why;
                return false;
            }
            // What the real step does on the process handle it still holds: report the image the created process runs.
            // Empty means the step could not ask, which is how every row that does not set `observed_image` leaves it.
            plan.observed_image = observed_image;
            process_id = started_pid;
            return true;
        };
        options.log = [this](int32_t, const std::string& line) { log_lines.push_back(line); };
        return std::make_unique<AgentLaunch>(std::move(options));
    }

    static std::wstring CanonicalInTest(const std::filesystem::path& path) {
        const HANDLE handle =
            CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return {};
        std::wstring text;
        const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (needed > 0) {
            text.assign(needed, L'\0');
            const DWORD written =
                GetFinalPathNameByHandleW(handle, text.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            text.resize(written < needed ? written : 0);
        }
        CloseHandle(handle);
        if (text.rfind(L"\\\\?\\", 0) == 0)
            text.erase(0, 4);
        while (text.size() > 3 && text.back() == L'\\')
            text.pop_back();
        return text;
    }

    // The command line the body should build for `program_wire` plus `arguments`: the canonical program in quotes, then
    // the arguments exactly as they arrived.
    std::wstring ExpectedCommandLine(const std::wstring& canonical, std::wstring_view arguments) const {
        std::wstring text = L"\"" + canonical + L"\"";
        if (!arguments.empty()) {
            text.push_back(L' ');
            text.append(arguments);
        }
        return text;
    }

    std::filesystem::path base_;
    std::wstring canonical_base_;
    std::wstring canonical_game_;
    std::vector<AgentLaunchPlan> plans;
    std::vector<std::string> log_lines;
    bool start_result = true;
    std::string start_why = "Windows denied starting it (Win32 5)";
    uint32_t started_pid = 4321;
    // The image the injected start reports for the process it "created". Empty is "the step could not ask".
    std::wstring observed_image;
};

// A launch admits the program, quotes the canonical path, keeps the arguments and answers the started process.
TEST_F(AgentLaunchTest, ALaunchStartsTheAdmittedProgramWithItsOwnArguments) {
    const auto body = MakeBody();
    const std::string command_line = Wire(base_ / "game.exe") + " -novid -dx11";
    const AgentFrame reply = body->Launch(LaunchRequest(0, command_line));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields.size(), 1u);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.fields[0], static_cast<int64_t>(started_pid));
    std::string expected_wire;
    ASSERT_TRUE(WideToUtf8(canonical_game_, expected_wire));
    EXPECT_EQ(reply.strings[0], expected_wire) << "the reply names the program that was started, not the spelling sent";
    ASSERT_EQ(plans.size(), 1u);
    EXPECT_EQ(plans[0].program, canonical_game_);
    EXPECT_EQ(plans[0].command_line, ExpectedCommandLine(canonical_game_, L"-novid -dx11"));
    EXPECT_EQ(plans[0].working_directory, canonical_base_);
    // One line per launch, carrying the identifier and no path.
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("launched pid 4321"), std::string::npos) << log_lines[0];
    EXPECT_EQ(log_lines[0].find("game.exe"), std::string::npos) << "a program's path is not a log line";
}

// A program whose path carries a space is quoted by the wire and arrives as one argument: the body quotes the canonical
// path itself, so the quoting the caller used never decides the program.
TEST_F(AgentLaunchTest, AQuotedProgramWithASpaceIsOneArgument) {
    const auto body = MakeBody();
    const AgentFrame reply = body->Launch(LaunchRequest(0, "\"" + Wire(base_ / "my game.exe") + "\" --windowed"));
    ExpectOk(reply);
    ASSERT_EQ(plans.size(), 1u);
    EXPECT_EQ(plans[0].program, CanonicalInTest(base_ / "my game.exe"));
    EXPECT_EQ(plans[0].command_line,
              ExpectedCommandLine(CanonicalInTest(base_ / "my game.exe"), L"--windowed"));
}

// The launch is admitted by its shape, not against the file operations' roots: a program outside every root - which is
// where games live - is started, because the roots describe where CaptureEngine writes and not what the person may run.
TEST_F(AgentLaunchTest, AProgramOutsideEveryRootIsStillStarted) {
    const auto body = MakeBody();
    const AgentFrame reply = body->Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
    ExpectOk(reply);
    EXPECT_EQ(plans.size(), 1u) << "a launch is not confined to the file operations' roots";
}

// A flag this build does not perform is refused rather than ignored: a URI launch sent as flag 1 must not silently
// become a program launch.
TEST_F(AgentLaunchTest, AnUnknownFlagIsRefusedWithoutStartingAnything) {
    const auto body = MakeBody();
    const AgentFrame reply = body->Launch(LaunchRequest(1, "steam://rungameid/730"));
    ExpectRefused(reply, "0 is the only value");
    EXPECT_TRUE(plans.empty());
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("launch refused: flags"), std::string::npos) << log_lines[0];
}

// Every spelling that names no program is refused before the file system is asked anything.
TEST_F(AgentLaunchTest, ASpellingThatNamesNoProgramIsRefused) {
    const auto body = MakeBody();
    struct Row {
        const char* command_line;
        const char* sentence;
    };
    const Row rows[] = {
        {"", "names no program"},
        {"   ", "names no program"},
        {"\"", "names no program"},
        {"\"\"", "names no program"},
    };
    for (const Row& row : rows) {
        const AgentFrame reply = body->Launch(LaunchRequest(0, row.command_line));
        ExpectRefused(reply, row.sentence);
    }
    EXPECT_TRUE(plans.empty());
}

// The path rules are the file operations' rules: a relative path, a UNC path, a device path and a `..` climb are each
// refused with the sentence that already exists, and the start step is never called.
TEST_F(AgentLaunchTest, APathTheRulesRefuseNeverReachesTheStart) {
    const auto body = MakeBody();
    struct Row {
        std::string command_line;
        const char* sentence;
    };
    const std::vector<Row> rows = {
        {"game.exe", "not an absolute drive path"},
        {"\\\\server\\share\\game.exe", "network location"},
        {"\\\\?\\C:\\Games\\game.exe", "device path"},
        {Wire(base_ / "folder") + "\\..\\game.exe", "climbs out of its folder"},
        {"C:\\CON\\game.exe", "reserved device name"},
    };
    for (const Row& row : rows) {
        const AgentFrame reply = body->Launch(LaunchRequest(0, row.command_line));
        ExpectRefused(reply, row.sentence);
    }
    EXPECT_TRUE(plans.empty());
}

// A program that is not there, and a folder in place of one, are the two refusals a page has to tell apart.
TEST_F(AgentLaunchTest, AProgramThatIsNotAFileIsRefused) {
    const auto body = MakeBody();
    const AgentFrame missing = body->Launch(LaunchRequest(0, Wire(base_ / "absent.exe")));
    ExpectRefused(missing);
    EXPECT_NE(missing.strings[0].find("could not be opened"), std::string::npos) << missing.strings[0];
    EXPECT_NE(missing.strings[0].find("Win32 2"), std::string::npos) << "the code says why";

    const AgentFrame folder = body->Launch(LaunchRequest(0, Wire(base_ / "folder")));
    ExpectRefused(folder, "not a file");
    EXPECT_TRUE(plans.empty());
}

// A junction as the final element is refused even though it points at a real folder: a launch starts the object the
// page named, and a link is a different object that can be repointed after the check.
TEST_F(AgentLaunchTest, ALinkAsTheFinalElementIsRefused) {
    const auto body = MakeBody();
    const AgentFrame reply = body->Launch(LaunchRequest(0, Wire(base_ / "linked")));
    ExpectRefused(reply, "link or a junction");
    EXPECT_TRUE(plans.empty());
}

// A start the platform refuses answers its own sentence, and the process identifier is not invented.
TEST_F(AgentLaunchTest, ARefusedStartAnswersItsSentenceAndNoPid) {
    const auto body = MakeBody();
    start_result = false;
    const AgentFrame reply = body->Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
    ExpectRefused(reply, "Windows denied starting it");
    ASSERT_EQ(plans.size(), 1u);
    ASSERT_EQ(log_lines.size(), 1u);
    EXPECT_NE(log_lines[0].find("launch refused: create"), std::string::npos) << log_lines[0];
}

// The created process is not always the program admission answered: the kernel resolves that path once more, so a file
// swapped in - or a junction created at an ancestor name - changes what runs. The program is running by then, so the
// difference is one log line and the reply keeps its pid, and a spelling that differs only by case is no difference.
TEST_F(AgentLaunchTest, AStartedImageThatIsNotTheAdmittedPathIsALogLineAndNotARefusal) {
    observed_image = canonical_game_ + L".swapped";
    const auto body = MakeBody();
    const AgentFrame differing = body->Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
    ExpectOk(differing);
    ASSERT_EQ(differing.fields.size(), 1u);
    EXPECT_EQ(differing.fields[0], static_cast<int64_t>(started_pid)) << "the program runs, so the pid is the answer";
    ASSERT_EQ(log_lines.size(), 2u);
    EXPECT_NE(log_lines[0].find("launched pid 4321"), std::string::npos) << log_lines[0];
    EXPECT_NE(log_lines[1].find("not the path admission answered"), std::string::npos) << log_lines[1];
    EXPECT_EQ(log_lines[1].find("game.exe"), std::string::npos) << "the note carries no path";
    // Windows compares paths without regard to case, so the same path in upper case must write no note at all.
    std::wstring upper = canonical_game_;
    for (wchar_t& character : upper) {
        if (character >= L'a' && character <= L'z')
            character = static_cast<wchar_t>(character - L'a' + L'A');
    }
    ASSERT_NE(upper, canonical_game_) << "the fixture's path must differ in case for this to mean anything";
    observed_image = upper;
    const AgentFrame same = body->Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
    ExpectOk(same);
    ASSERT_EQ(log_lines.size(), 3u) << "the pid line only: that image is the admitted path";
    EXPECT_NE(log_lines[2].find("launched pid 4321"), std::string::npos) << log_lines[2];
}

// A started program whose canonical name cannot be written as UTF-8 still answers the identifier that started it: the
// pid is logged before the encoding is attempted and the reply carries an empty path, because a refusal would say that
// nothing was started while the program runs. The row reaches such a name through its short (8.3) spelling, which is
// ordinary text; the long name carries an unpaired surrogate, which UTF-8 has no encoding for. A volume that refuses
// such a name, or has no short names, skips the row.
TEST_F(AgentLaunchTest, AStartedProgramThatCannotBeDescribedKeepsItsPid) {
    std::wstring name = L"broken-";
    name.push_back(static_cast<wchar_t>(0xD800));
    name += L".exe";
    const std::filesystem::path broken = base_ / name;
    const HANDLE handle = CreateFileW(broken.c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        GTEST_SKIP() << "this volume refuses a name with an unpaired surrogate";
    CloseHandle(handle);
    wchar_t short_path[MAX_PATH] = {};
    const DWORD short_length = GetShortPathNameW(broken.c_str(), short_path, MAX_PATH);
    if (short_length == 0 || short_length >= MAX_PATH || std::wstring(short_path) == broken.wstring())
        GTEST_SKIP() << "this volume has no short name for that file";
    const auto body = MakeBody();
    const AgentFrame reply = body->Launch(LaunchRequest(0, Wire(std::filesystem::path(short_path))));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 1u);
    EXPECT_EQ(reply.fields[0], static_cast<int64_t>(started_pid));
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_TRUE(reply.strings[0].empty()) << "the name cannot be described, so the reply carries no path";
    ASSERT_EQ(log_lines.size(), 2u);
    EXPECT_NE(log_lines[0].find("launched pid 4321"), std::string::npos)
        << "the pid is logged before the encoding is attempted";
    EXPECT_NE(log_lines[1].find("no path this build can describe"), std::string::npos) << log_lines[1];
}

// A start step that says nothing still yields a sentence the page can render, and a build without a start step refuses
// rather than answering Ok with nothing.
TEST_F(AgentLaunchTest, AStartWithoutAWordingAndABuildWithoutAStartBothRefuse) {
    {
        AgentLaunchOptions options;
        options.start = [this](const AgentLaunchPlan& plan, uint32_t&, std::string& why) {
            plans.push_back(plan);
            why.clear();
            return false;
        };
        AgentLaunch body(std::move(options));
        const AgentFrame reply = body.Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
        ExpectRefused(reply, "could not be started as the desktop user");
    }
    {
        AgentLaunchOptions options;  // no start step at all
        AgentLaunch body(std::move(options));
        const AgentFrame reply = body.Launch(LaunchRequest(0, Wire(base_ / "game.exe")));
        ExpectRefused(reply, "cannot start a program");
    }
}

// A request without the fields its row declares is refused with the shape sentence, not read past its own vectors.
TEST_F(AgentLaunchTest, ARequestWithoutItsArgumentsIsRefused) {
    const auto body = MakeBody();
    AgentFrame request;
    request.request_id = 5;
    request.op = AgentOp::Launch;
    ExpectRefused(body->Launch(request), "did not carry the program");
    EXPECT_TRUE(plans.empty());
}

// The op is installed by the body, and a service without it answers "not implemented in this build" instead - the
// difference the agent's whole pending-sentence rule exists for.
TEST(WebUiAgentLaunchService, InstallingTheBodyIsWhatMakesTheOpImplemented) {
    AgentLaunchOptions options;
    options.start = [](const AgentLaunchPlan&, uint32_t& process_id, std::string&) {
        process_id = 7;
        return true;
    };
    AgentLaunch body(std::move(options));
    AgentService without;
    EXPECT_FALSE(without.implemented(AgentOp::Launch));
    body.Install(without);
    EXPECT_TRUE(without.implemented(AgentOp::Launch));
}

// The command line split, as a table: the three spellings that name no program, and the two that do.
TEST(WebUiAgentLaunchSplit, TheCommandLineSplitsIntoAProgramAndItsArguments) {
    struct Row {
        const wchar_t* text;
        bool ok;
        const wchar_t* program;
        const wchar_t* arguments;
    };
    const Row rows[] = {
        {L"", false, L"", L""},
        {L"   ", false, L"", L""},
        {L"\"", false, L"", L""},
        {L"\"\"", false, L"", L""},
        {L"\"C:\\Games\\my game.exe\"", true, L"C:\\Games\\my game.exe", L""},
        {L"\"C:\\Games\\my game.exe\" -novid", true, L"C:\\Games\\my game.exe", L"-novid"},
        {L"C:\\Games\\game.exe", true, L"C:\\Games\\game.exe", L""},
        {L"C:\\Games\\game.exe  -dx11  -w 1920", true, L"C:\\Games\\game.exe", L"-dx11  -w 1920"},
        // The shape a launch line reaches the split in: leading blanks before an unquoted program, which is what
        // `launch= C:\Games\game.exe` holds. Without the skip the program is the empty text before the first blank.
        {L"  C:\\Games\\game.exe -x", true, L"C:\\Games\\game.exe", L"-x"},
    };
    for (const Row& row : rows) {
        std::wstring_view program;
        std::wstring_view arguments;
        EXPECT_EQ(SplitLaunchCommandLine(row.text, program, arguments), row.ok) << row.text;
        EXPECT_EQ(program, std::wstring_view(row.program)) << row.text;
        EXPECT_EQ(arguments, std::wstring_view(row.arguments)) << row.text;
    }
}

// ---- Who performs a launch (frontend/webui/webui_launch.cpp) ------------------------------------------------

CommandResult RuntimeLaunch(std::string_view command) {
    CommandResult result;
    result.outcome = CommandOutcome::Accepted;
    result.request = 99;
    result.path = std::string("runtime:") + std::string(command);
    return result;
}

// The decision a row hands the seam. The answer is a required constructor argument (webui_launch.h), so a row cannot
// reach LaunchTarget without saying which tray it is.
LaunchOptions OptionsFor(TrayIntegrity integrity) {
    return LaunchOptions([integrity] { return integrity; });
}

// An ordinary tray is the user: the runtime's own launch runs and the agent is never asked, which is what keeps the
// suspended-start-and-hook behaviour the product documents for ce_target_launch.
TEST(WebUiLaunch, AnOrdinaryTrayLaunchesThroughTheRuntimeAndNotTheAgent) {
    FakeAgent agent;
    LaunchOptions options = OptionsFor(TrayIntegrity::DesktopUser);
    options.as_this_user = RuntimeLaunch;
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe -novid");
    EXPECT_EQ(result.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(result.request, 99u);
    EXPECT_EQ(result.path, "runtime:C:\\Games\\game.exe -novid");
    EXPECT_EQ(agent.requests().size(), 0u) << "an ordinary tray must not wake the agent for a launch";
}

// An elevated tray asks the agent, one request with the documented row, and answers what the agent answered.
TEST(WebUiLaunch, AnElevatedTrayAsksTheAgentWithOneLaunchRequest) {
    FakeAgent agent;
    agent.Succeed(AgentOp::Launch, {4321}, {"C:\\Games\\game.exe"});
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe -novid");
    EXPECT_EQ(result.outcome, CommandOutcome::Accepted);
    EXPECT_EQ(result.process_id, 4321u);
    EXPECT_EQ(result.path, "C:\\Games\\game.exe");
    EXPECT_EQ(result.request, 0u) << "another process's launch is not a ce_request_t";
    ASSERT_EQ(agent.requests().size(), 1u);
    const AgentFrame& request = agent.requests()[0];
    EXPECT_EQ(request.op, AgentOp::Launch);
    ASSERT_EQ(request.fields.size(), 1u);
    EXPECT_EQ(request.fields[0], 0) << "flags 0 is the only launch this build performs";
    ASSERT_EQ(request.strings.size(), 1u);
    EXPECT_EQ(request.strings[0], "C:\\Games\\game.exe -novid") << "the resolved command line travels unchanged";
}

// The agent's refusal sentence is the page's sentence, not a second one invented on the tray side.
TEST(WebUiLaunch, TheAgentsRefusalReachesThePageInItsOwnWords) {
    FakeAgent agent;
    agent.Refuse(AgentOp::Launch, AgentStatus::Refused, "The path is not an absolute drive path.");
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Rejected);
    EXPECT_EQ(result.message, "The path is not an absolute drive path.");
    EXPECT_EQ(result.process_id, 0u);
}

// Without an agent process the elevated launch is unavailable, and the seam's own sentence says so.
TEST(WebUiLaunch, NoAgentMeansUnavailableWithTheSeamsSentence) {
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = nullptr;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Unavailable);
    EXPECT_EQ(result.message, "The desktop-user agent is not running.");
    EXPECT_EQ(result.process_id, 0u);
}

// An agent that is running but has no body for this op answers NotImplementedInThisBuild, and the tray has to read
// that as the action being missing rather than as a refusal: a real agent without the body would otherwise answer 409
// about a launch nobody refused. A bare FakeAgent is that agent - it answers the pending reply - while a NoAgentLink
// would answer Unavailable itself and let this mapping break without a row failing.
TEST(WebUiLaunch, AnAgentWithoutTheBodyIsUnavailable) {
    FakeAgent agent;
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Unavailable) << "not implemented is not a refusal";
    EXPECT_EQ(result.process_id, 0u);
    ASSERT_EQ(agent.requests().size(), 1u) << "the row must be the mapping, not a short cut past the agent";
    EXPECT_EQ(result.message, "Starting a program as the desktop user is not implemented in this build.");
}

// A NoAgentLink says Unavailable itself, and that status must travel as it is rather than be read as a refusal.
TEST(WebUiLaunch, ANoAgentLinkIsUnavailableWithItsOwnSentence) {
    NoAgentLink link("The desktop-user agent is not running.");
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = &link;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Unavailable);
    EXPECT_EQ(result.message, "The desktop-user agent is not running.");
}

// An empty command never builds a frame the Launch row cannot carry (its string must be one byte at least).
TEST(WebUiLaunch, AnEmptyCommandIsRefusedBeforeItReachesTheAgent) {
    FakeAgent agent;
    LaunchOptions options = OptionsFor(TrayIntegrity::Elevated);
    options.as_this_user = RuntimeLaunch;
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "");
    EXPECT_EQ(result.outcome, CommandOutcome::Rejected);
    EXPECT_EQ(result.message, "Enter a program or a link to launch.");
    EXPECT_EQ(agent.requests().size(), 0u);
}

// The probe is required at construction, and a probe that is empty is still answered as unavailable rather than read
// as "the desktop user": inside an elevated tray that reading would start a user-writable program with the tray's own
// token, which is the escalation the agent exists to prevent.
TEST(WebUiLaunch, AMissingIntegrityProbeIsUnavailableAndStartsNothing) {
    bool launched = false;
    FakeAgent agent;
    LaunchOptions options{LaunchOptions::IntegrityProbe()};
    options.as_this_user = [&launched](std::string_view) {
        launched = true;
        return CommandResult{};
    };
    options.agent = &agent;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Unavailable);
    EXPECT_EQ(result.message, "This build cannot tell whether it may start a program.");
    EXPECT_FALSE(launched) << "an unknown integrity must start nothing";
    EXPECT_EQ(agent.requests().size(), 0u);
}

// ---- The route's answers (frontend/webui/webui_router.cpp) --------------------------------------------------

RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 7 + 3);
        return true;
    };
}

// One server over the in-memory transport and the fake runtime, so the launch route's status and body are checked
// without a socket and without a runtime.
struct LaunchRouteFixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::vector<std::string> log;
    std::unique_ptr<WebUiServer> server;
    bool started = false;

    LaunchRouteFixture() {
        std::string error;
        if (!assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"}}), error))
            log.push_back(error);
        WebUiServerConfig config;
        config.app_version = "1.2.3";
        server = std::make_unique<WebUiServer>(transport, runtime, preferences, assets, FixedRandom(),
                                               [this](int32_t, const std::string& line) { log.push_back(line); },
                                               config);
        std::string start_error;
        started = server->Start(start_error);
        if (!started)
            log.push_back(start_error);
    }

    std::string prefix() const { return "/s/" + server->session_prefix(); }
    std::string host() const { return "127.0.0.1:" + std::to_string(transport.bound_port); }

    // The bootstrap handshake: one link, then the Launch request carrying `body`.
    std::string Launch(const std::string& body) {
        const std::string token = server->IssueBootstrapToken(0);
        const std::string auth = "GET " + prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " + host() +
                                 "\r\nConnection: close\r\n\r\n";
        const auto first = transport.Connect();
        transport.Deliver(first, auth);
        server->RunOnce(0, 0);
        std::string answer = transport.Output(first);
        const std::string marker = "Set-Cookie: ce_sid=";
        const size_t begin = answer.find(marker);
        if (begin == std::string::npos)
            return answer;
        const size_t value_begin = begin + marker.size();
        const size_t value_end = answer.find(';', value_begin);
        const std::string cookie = "ce_sid=" + answer.substr(value_begin, value_end - value_begin);
        const auto second = transport.Connect();
        transport.Deliver(second, "POST " + prefix() + "/api/v1/commands/target/launch HTTP/1.1\r\nHost: " + host() +
                                      "\r\nCookie: " + cookie + "\r\nX-CE-CSRF: " + server->csrf_token() +
                                      "\r\nContent-Length: " + std::to_string(body.size()) +
                                      "\r\nConnection: close\r\n\r\n" + body);
        server->RunOnce(10, 0);
        return transport.Output(second);
    }
};

// The route writes the started program beside the request, because that answer comes from another process.
TEST(WebUiLaunchRoute, ASuccessfulLaunchAnswersTheStartedProgram) {
    LaunchRouteFixture fixture;
    ASSERT_TRUE(fixture.started);
    fixture.runtime.launch_result = {CommandOutcome::Accepted, 0, "", 4321, "C:\\Games\\game.exe"};
    const std::string response = fixture.Launch("{\"command\":\"C:\\\\Games\\\\game.exe\"}");
    EXPECT_NE(response.find("200"), std::string::npos) << response;
    EXPECT_NE(response.find("\"pid\":4321"), std::string::npos) << response;
    EXPECT_NE(response.find("\"path\":\"C:\\\\Games\\\\game.exe\""), std::string::npos) << response;
}

// A launch the agent refused is the runtime refusing now: 409 with the agent's sentence.
TEST(WebUiLaunchRoute, ARefusedLaunchCarriesTheAgentsSentence) {
    LaunchRouteFixture fixture;
    ASSERT_TRUE(fixture.started);
    fixture.runtime.launch_result = {CommandOutcome::Rejected, 0, "The path is a link or a junction.", 0, ""};
    const std::string response = fixture.Launch("{\"command\":\"C:\\\\Games\\\\game.exe\"}");
    EXPECT_NE(response.find("409"), std::string::npos) << response;
    EXPECT_NE(response.find("link or a junction"), std::string::npos) << response;
}

// No agent process is the one answer that used to be a fixed 501 about elevation: it is now the seam's sentence, and a
// request with no command keeps the route's own wording.
TEST(WebUiLaunchRoute, NoAgentAndNoCommandKeepTheirOwnSentences) {
    LaunchRouteFixture fixture;
    ASSERT_TRUE(fixture.started);
    fixture.runtime.launch_result = {CommandOutcome::Unavailable, 0, "The desktop-user agent is not running.", 0, ""};
    const std::string no_agent = fixture.Launch("{\"command\":\"C:\\\\Games\\\\game.exe\"}");
    EXPECT_NE(no_agent.find("501"), std::string::npos) << no_agent;
    EXPECT_NE(no_agent.find("desktop-user agent is not running"), std::string::npos) << no_agent;
    const std::string no_command = fixture.Launch("{}");
    EXPECT_NE(no_command.find("400"), std::string::npos) << no_command;
    EXPECT_NE(no_command.find("Enter a program or a link to launch."), std::string::npos) << no_command;
}

TEST(AgentLaunchUriTest, AllowsGameLauncherSchemesAndRejectsUnsafeSchemes) {
    std::wstring uri;
    std::string scheme;
    EXPECT_TRUE(ce::frontend::agent::IsAllowedGameLaunchUri(L"steam://rungameid/730", uri, scheme));
    EXPECT_EQ(scheme, "steam");
    EXPECT_EQ(uri, L"steam://rungameid/730");
    EXPECT_TRUE(ce::frontend::agent::IsAllowedGameLaunchUri(
        L"com.epicgames.launcher://apps/Fn?action=launch&silent=true", uri, scheme));
    EXPECT_EQ(scheme, "com.epicgames.launcher");
    EXPECT_FALSE(ce::frontend::agent::IsAllowedGameLaunchUri(L"file:///C:/Windows/notepad.exe", uri, scheme));
    EXPECT_FALSE(ce::frontend::agent::IsAllowedGameLaunchUri(L"https://example.invalid/run", uri, scheme));
    EXPECT_FALSE(ce::frontend::agent::IsAllowedGameLaunchUri(L"ms-msdt://x", uri, scheme));
    EXPECT_FALSE(ce::frontend::agent::IsAllowedGameLaunchUri(L"steam://rungameid/730 --bad", uri, scheme));
    EXPECT_FALSE(ce::frontend::agent::IsAllowedGameLaunchUri(L"steam://", uri, scheme));

    std::vector<std::wstring> opened;
    std::vector<std::string> logs;
    ce::frontend::agent::AgentLaunchOptions options;
    options.open_uri = [&opened](const std::wstring& target, std::string&) {
        opened.push_back(target);
        return true;
    };
    options.log = [&logs](int32_t, const std::string& line) { logs.push_back(line); };
    ce::frontend::agent::AgentLaunch body(std::move(options));

    AgentFrame ok_req = MakeAgentRequest(AgentOp::Launch, 1);
    ok_req.fields.push_back(0);
    ok_req.strings.push_back("steam://rungameid/730");
    const AgentFrame ok_reply = body.Launch(ok_req);
    EXPECT_EQ(ok_reply.status, AgentStatus::Ok);
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_EQ(opened[0], L"steam://rungameid/730");
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_EQ(logs[0], "launched uri (steam)");

    AgentFrame bad_req = MakeAgentRequest(AgentOp::Launch, 2);
    bad_req.fields.push_back(0);
    bad_req.strings.push_back("https://example.invalid");
    const AgentFrame bad_reply = body.Launch(bad_req);
    EXPECT_EQ(bad_reply.status, AgentStatus::Refused);
    EXPECT_EQ(opened.size(), 1u);
}

}  // namespace
