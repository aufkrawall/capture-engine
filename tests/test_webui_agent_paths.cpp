// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Path confinement for the desktop-user agent (llm-wiki/webui.md, slice 1C item 4). This is the acceptance table:
// every row is one way a path that arrived on the wire can name something the agent must not touch, and every row
// asserts the rule that refuses it by name. The folders and links are real, in a temporary tree this test owns:
// refusing a junction cannot be tested against a string, and a rule that only holds for text is not a rule.
#include "frontend/agent/agent_paths.h"

#include "tests/scoped_test_directory.h"

#include <gtest/gtest.h>

#include <winioctl.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using ce::frontend::agent::AddAgentRoots;
using ce::frontend::agent::AdmitExistingPath;
using ce::frontend::agent::AdmitNewPath;
using ce::frontend::agent::AgentPathAnswer;
using ce::frontend::agent::AgentPathKind;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentPathRefusalSentence;
using ce::frontend::agent::AgentRootArgument;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::CheckWirePath;
using ce::frontend::agent::NearestExistingFolder;
using ce::frontend::agent::ResolvePickedFolder;
using ce::frontend::agent::Utf8ToWide;
using ce::frontend::agent::WideToUtf8;

// The canonical spelling of `path`, computed here and not through the code under test, so an expectation never
// depends on the answer it checks. Windows reports "\\?\"-prefixed text; the confinement is expected to drop that.
std::wstring CanonicalInTest(const std::filesystem::path& path) {
    const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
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

std::string Wire(const std::filesystem::path& path) {
    std::string text;
    WideToUtf8(path.wstring(), text);
    return text;
}

// The same spelling with its ASCII letters in the other case. Windows resolves both to the same file, which is what
// the root comparison has to do as well.
std::string UppercaseAscii(std::string text) {
    for (char& character : text) {
        if (character >= 'a' && character <= 'z')
            character = static_cast<char>(character - 'a' + 'A');
    }
    return text;
}

std::wstring LowercaseAscii(std::wstring text) {
    for (wchar_t& character : text) {
        if (character >= L'A' && character <= L'Z')
            character = static_cast<wchar_t>(character - L'A' + L'a');
    }
    return text;
}

// Turns the empty folder `path` into a junction to `target`, which needs no privilege: a symbolic link would need
// SeCreateSymbolicLinkPrivilege or developer mode, and the rule under test must hold for both.
bool MakeJunction(const std::filesystem::path& path, const std::filesystem::path& target, DWORD* error = nullptr) {
    // The mount point's reparse data, in the layout the toolchain's own ntdef.h gives it: the four offsets and
    // lengths, then PathBuffer. Only the symbolic-link variant carries a Flags field, so PathBuffer starts at 16 and
    // adding one here shifts both names and makes DeviceIoControl answer ERROR_INVALID_REPARSE_DATA. This toolchain
    // ships REPARSE_DATA_BUFFER, but it is an NT-level header; the static assertion keeps the layout honest instead.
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

// The tree every row works in. It is a folder the test creates and deletes, so nothing here depends on the machine's
// own user folders, and the links are real junctions to real folders.
class AgentPathsTest : public ::testing::Test {
protected:
    void SetUp() override {
        folder_.emplace("agent_paths");
        base_ = folder_->path();
        // "<base>/roots/out" and "<base>/roots/videos" are the two roots; "out-evil" shares the text prefix of the
        // first one, which is the spelling a plain string compare would wrongly admit.
        out_ = base_ / "roots" / "out";
        videos_ = base_ / "roots" / "videos";
        evil_ = base_ / "roots" / "out-evil";
        outside_ = base_ / "outside";
        // The two junction folders have to exist first: FSCTL_SET_REPARSE_POINT converts an empty directory in place
        // and answers ERROR_FILE_NOT_FOUND for a path that is not there yet.
        for (const std::filesystem::path& folder :
             {out_, videos_, evil_, outside_, out_ / "sub", out_ / "link-out", out_ / "link-in"})
            ASSERT_TRUE(std::filesystem::create_directories(folder));
        ASSERT_TRUE(WriteBytes(out_ / "note.txt", "hello"));
        ASSERT_TRUE(WriteBytes(out_ / "sub" / "inner.txt", "inner"));
        ASSERT_TRUE(WriteBytes(videos_ / "clip.mkv", "clip"));
        ASSERT_TRUE(WriteBytes(evil_ / "x.txt", "evil"));
        ASSERT_TRUE(WriteBytes(outside_ / "secret.txt", "secret"));
        // One junction that resolves inside the admitted folder and one that leaves it: both are links, and the rule
        // refuses a link whichever way it points.
        DWORD junctionError = ERROR_SUCCESS;
        ASSERT_TRUE(MakeJunction(out_ / "link-out", outside_, &junctionError))
            << "the junction that leaves the root could not be made (Win32 error " << junctionError << ")";
        ASSERT_TRUE(MakeJunction(out_ / "link-in", out_ / "sub", &junctionError))
            << "the junction that stays inside the root could not be made (Win32 error " << junctionError << ")";
        ASSERT_TRUE(roots_.Add(out_.wstring(), refusal_)) << AgentPathRefusalName(refusal_);
        ASSERT_TRUE(roots_.Add(videos_.wstring(), refusal_)) << AgentPathRefusalName(refusal_);
    }

    AgentPathAnswer Admit(const std::filesystem::path& path, AgentPathKind kind) const {
        return AdmitExistingPath(roots_, Wire(path), kind);
    }

    std::optional<ce::test_support::ScopedTestDirectory> folder_;
    std::filesystem::path base_;
    std::filesystem::path out_;
    std::filesystem::path videos_;
    std::filesystem::path evil_;
    std::filesystem::path outside_;
    AgentRoots roots_;
    AgentPathRefusal refusal_ = AgentPathRefusal::None;
};

// A refused answer must be something the page can render and the session can send: the handle is gone, the canonical
// text is gone, and the answer names exactly one rule.
std::string NetworkFolderForTest() {
    wchar_t value[1024] = {};
    const DWORD length = GetEnvironmentVariableW(L"CE_TEST_NETWORK_FOLDER", value, 1024);
    std::string folder;
    if (length != 0 && length < 1024)
        WideToUtf8(value, folder);
    return folder;
}

void ExpectRefused(const AgentPathAnswer& answer, AgentPathRefusal expected) {
    EXPECT_EQ(answer.refusal, expected) << AgentPathRefusalName(answer.refusal);
    EXPECT_FALSE(answer.ok());
    EXPECT_FALSE(answer.handle);
    EXPECT_TRUE(answer.canonical.empty());
    EXPECT_STRNE(AgentPathRefusalName(expected), "unknown");
    EXPECT_STRNE(AgentPathRefusalSentence(expected), "");
}

// Every fixture with a link relies on this: the folder goes, what the link points at stays.
TEST(ScopedTestDirectoryTest, TakesALinkAwayAndLeavesItsTarget) {
    const ce::test_support::ScopedTestDirectory target("link_target");
    ASSERT_TRUE(WriteBytes(target.path() / "kept.txt", "kept"));
    std::filesystem::path folder;
    {
        const ce::test_support::ScopedTestDirectory linked("link_holder");
        folder = linked.path();
        ASSERT_TRUE(std::filesystem::create_directories(folder / "sub" / "link"));
        ASSERT_TRUE(MakeJunction(folder / "sub" / "link", target.path()));
        ASSERT_TRUE(std::filesystem::exists(folder / "sub" / "link" / "kept.txt"));
    }
    EXPECT_FALSE(std::filesystem::exists(folder));
    EXPECT_TRUE(std::filesystem::exists(target.path() / "kept.txt"));
}

TEST_F(AgentPathsTest, AdmitsAFileInsideARoot) {
    const AgentPathAnswer answer = Admit(out_ / "note.txt", AgentPathKind::File);
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(out_ / "note.txt"));
    EXPECT_TRUE(answer.handle);
    EXPECT_FALSE(answer.is_folder);
    EXPECT_EQ(answer.size_bytes, 5u);
}

TEST_F(AgentPathsTest, AdmitsAPathUnderTheSecondRoot) {
    // Either root admits: the rule is "inside one of the folders the settings name", not "inside the first one".
    const AgentPathAnswer answer = Admit(videos_ / "clip.mkv", AgentPathKind::File);
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(videos_ / "clip.mkv"));
}

TEST_F(AgentPathsTest, RefusesADotDotThatClimbsOutOfTheRoot) {
    ExpectRefused(Admit(out_ / ".." / "outside" / "secret.txt", AgentPathKind::File), AgentPathRefusal::ParentSegment);
    // The same climb written with forward slashes, which Win32 also accepts as separators.
    ExpectRefused(AdmitExistingPath(roots_, Wire(out_) + "/../outside/secret.txt", AgentPathKind::File),
                  AgentPathRefusal::ParentSegment);
}

TEST_F(AgentPathsTest, RefusesACurrentDirectorySegment) {
    ExpectRefused(Admit(out_ / "." / "note.txt", AgentPathKind::File), AgentPathRefusal::CurrentSegment);
}

TEST_F(AgentPathsTest, RefusesANameWithATrailingDot) {
    // Windows strips the dot, so this text names note.txt and would have opened it: the rule is load-bearing, not a
    // formality, and the assertion below proves the file really is reachable under the stripped name.
    const std::filesystem::path dotted = base_ / "roots" / "out" / "note.txt.";
    EXPECT_NE(GetFileAttributesW(dotted.c_str()), INVALID_FILE_ATTRIBUTES);
    ExpectRefused(Admit(dotted, AgentPathKind::File), AgentPathRefusal::TrailingDotOrSpace);
}

TEST_F(AgentPathsTest, RefusesANameWithATrailingSpace) {
    const std::filesystem::path spaced = base_ / "roots" / "out" / "note.txt ";
    EXPECT_NE(GetFileAttributesW(spaced.c_str()), INVALID_FILE_ATTRIBUTES);
    ExpectRefused(Admit(spaced, AgentPathKind::File), AgentPathRefusal::TrailingDotOrSpace);
}

TEST_F(AgentPathsTest, RefusesAShareNobodyConfiguredBeforeOpeningIt) {
    // Opening a share signs this account in to the server it names, so one the settings do not hold is refused by its
    // text: no Win32 code, because nothing was opened.
    for (const char* text : {"\\\\localhost\\C$\\Windows\\win.ini", "//localhost/share/file.txt"}) {
        const AgentPathAnswer answer = AdmitExistingPath(roots_, text, AgentPathKind::File);
        ExpectRefused(answer, AgentPathRefusal::OutsideRoots);
        EXPECT_EQ(answer.win32, 0u) << text;
    }
}

TEST_F(AgentPathsTest, ReadsTheTextOfANetworkPath) {
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\media\\Captures"), AgentPathRefusal::None);
    EXPECT_EQ(CheckWirePath(L"//nas/media"), AgentPathRefusal::None);
    EXPECT_EQ(CheckWirePath(L"\\\\nas"), AgentPathRefusal::NoShare);
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\"), AgentPathRefusal::NoShare);
    EXPECT_EQ(CheckWirePath(L"\\\\"), AgentPathRefusal::NoShare);
    // Share names that are Win32 objects and no folders, and the rules every path goes through.
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\pipe\\CE_WebUiAgent_x"), AgentPathRefusal::DevicePrefix);
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\IPC$"), AgentPathRefusal::DevicePrefix);
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\media\\..\\other"), AgentPathRefusal::ParentSegment);
    EXPECT_EQ(CheckWirePath(L"\\\\nas\\media\\NUL"), AgentPathRefusal::ReservedDeviceName);
}

TEST_F(AgentPathsTest, ANetworkRootIsKeptWithoutOpeningItAndAdmitsOnlyItsOwnShare) {
    // A name that cannot exist (RFC 6761 reserves .invalid), so a row that opened it would wait for the network.
    AgentRoots roots;
    AgentPathRefusal refusal = AgentPathRefusal::Empty;
    bool deferred = false;
    EXPECT_FALSE(roots.Add(L"\\\\nas.invalid\\media\\Captures\\", refusal, &deferred));
    EXPECT_EQ(refusal, AgentPathRefusal::None) << "nothing is wrong with it";
    EXPECT_TRUE(deferred);
    EXPECT_EQ(roots.deferred(), 1u);
    EXPECT_FALSE(roots.empty());
    EXPECT_TRUE(roots.MayContainNetworkPath(L"\\\\nas.invalid\\media\\Captures"));
    EXPECT_TRUE(roots.MayContainNetworkPath(L"\\\\NAS.invalid\\Media\\captures\\clip.mkv"));
    // A path on a local drive is answered without asking the server, and leaves the root waiting.
    EXPECT_FALSE(roots.Contains(CanonicalInTest(outside_)));
    EXPECT_EQ(roots.deferred(), 1u);
}

TEST_F(AgentPathsTest, DISABLED_WorksInANetworkFolderWhenOneIsNamed) {
    // Opt-in live-share check (read-only): set CE_TEST_NETWORK_FOLDER to a drive letter or "\\server\share\..." and run
    //   tests\unit_tests.exe --gtest_also_run_disabled_tests --gtest_filter=AgentPathsTest.DISABLED_*
    const std::string folder = NetworkFolderForTest();
    ASSERT_FALSE(folder.empty()) << "set CE_TEST_NETWORK_FOLDER to a real share folder before running this test";
    AgentRoots roots;
    std::vector<AgentRootArgument> refused;
    AddAgentRoots({folder}, roots, refused);
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_TRUE(refused[0].deferred);
    const AgentPathAnswer named = AdmitExistingPath(roots, folder, AgentPathKind::Folder);
    ASSERT_TRUE(named.ok()) << AgentPathRefusalName(named.refusal) << " " << named.win32;
    EXPECT_EQ(named.canonical.rfind(L"\\\\", 0), 0u) << "the kernel names the share";
    EXPECT_EQ(roots.size(), 1u);
    // The share's own spelling, which is what a reply carries back to the page, is admitted too.
    std::string share;
    ASSERT_TRUE(WideToUtf8(named.canonical, share));
    EXPECT_TRUE(AdmitExistingPath(roots, share, AgentPathKind::Folder).ok());
    // A picked folder keeps the spelling the person chose.
    std::wstring chosen;
    ASSERT_TRUE(Utf8ToWide(folder, chosen));
    const AgentPathAnswer picked = ResolvePickedFolder(chosen);
    ASSERT_TRUE(picked.ok()) << AgentPathRefusalName(picked.refusal);
    EXPECT_EQ(picked.canonical, chosen);
}

TEST_F(AgentPathsTest, NearestExistingFolderClimbsToAFolderThatExists) {
    EXPECT_EQ(NearestExistingFolder(outside_.wstring()).canonical, CanonicalInTest(outside_));
    EXPECT_EQ(NearestExistingFolder((outside_ / "not" / "yet").wstring()).canonical, CanonicalInTest(outside_));
    // A file is no folder, so its own folder is the answer.
    EXPECT_EQ(NearestExistingFolder((out_ / "note.txt").wstring()).canonical, CanonicalInTest(out_));
    EXPECT_FALSE(NearestExistingFolder(L"Captures").ok());
    EXPECT_FALSE(NearestExistingFolder(L"").ok());
}

TEST_F(AgentPathsTest, RefusesADevicePrefix) {
    std::string rest;
    ASSERT_TRUE(WideToUtf8(out_.wstring(), rest));
    std::string text = "\\\\?\\";
    text += rest + "\\note.txt";
    ExpectRefused(AdmitExistingPath(roots_, text, AgentPathKind::File), AgentPathRefusal::DevicePrefix);
    // The other prefix, which reaches the object manager the same way, and both of them written with forward slashes:
    // the rules see one normalized string, so "//?/C:/..." is the same request as "\\?\C:\...".
    ExpectRefused(AdmitExistingPath(roots_, "\\\\.\\C:\\Windows\\win.ini", AgentPathKind::File),
                  AgentPathRefusal::DevicePrefix);
    ExpectRefused(AdmitExistingPath(roots_, "//./C:/Windows/win.ini", AgentPathKind::File),
                  AgentPathRefusal::DevicePrefix);
    ExpectRefused(AdmitExistingPath(roots_, "//?/" + rest + "/note.txt", AgentPathKind::File),
                  AgentPathRefusal::DevicePrefix);
}

TEST_F(AgentPathsTest, RefusesAPathThatOnlySharesARootPrefix) {
    // "<base>/roots/out-evil/x.txt" starts with the text of the root "<base>/roots/out" and is a different folder. A
    // prefix compare would admit it; the boundary compare refuses it, and the file exists so only that rule can be the
    // reason.
    EXPECT_NE(GetFileAttributesW((evil_ / "x.txt").c_str()), INVALID_FILE_ATTRIBUTES);
    ExpectRefused(Admit(evil_ / "x.txt", AgentPathKind::File), AgentPathRefusal::OutsideRoots);
}

TEST_F(AgentPathsTest, RefusesAPathOutsideEveryRoot) {
    ExpectRefused(Admit(outside_ / "secret.txt", AgentPathKind::File), AgentPathRefusal::OutsideRoots);
    // The base folder itself is not a root either, even though it contains one.
    ExpectRefused(Admit(base_, AgentPathKind::Folder), AgentPathRefusal::OutsideRoots);
}

TEST_F(AgentPathsTest, RefusesAJunctionThatPointsInsideARoot) {
    // A link is refused whichever way it points: it is a different object from the folder the page named, and it can
    // be repointed after any check that only looked once.
    ExpectRefused(Admit(out_ / "link-in", AgentPathKind::Folder), AgentPathRefusal::ReparsePoint);
}

TEST_F(AgentPathsTest, RefusesAReparsePointThatPointsOutside) {
    // The link itself is the target here, and the open never follows it.
    ExpectRefused(Admit(out_ / "link-out", AgentPathKind::Folder), AgentPathRefusal::ReparsePoint);
}

TEST_F(AgentPathsTest, RefusesAPathThroughAJunctionThatPointsOutside) {
    // The final element is an ordinary file, so no reparse attribute catches it: the kernel resolves the junction
    // while it opens, and the answer is refused because the path it reports is not under a root.
    ExpectRefused(Admit(out_ / "link-out" / "secret.txt", AgentPathKind::File), AgentPathRefusal::OutsideRoots);
    // A junction that points inside is admitted only through its resolved spelling, never through the link name.
    const AgentPathAnswer through = Admit(out_ / "link-in" / "inner.txt", AgentPathKind::File);
    ASSERT_TRUE(through.ok()) << AgentPathRefusalName(through.refusal);
    EXPECT_EQ(through.canonical, CanonicalInTest(out_ / "sub" / "inner.txt"));
    EXPECT_EQ(through.canonical.find(L"link-in"), std::wstring::npos);
}

TEST_F(AgentPathsTest, RefusesEveryPathWhenThereIsNoRoot) {
    const AgentRoots none;
    ExpectRefused(AdmitExistingPath(none, Wire(out_ / "note.txt"), AgentPathKind::File), AgentPathRefusal::NoRoots);
}

TEST_F(AgentPathsTest, RefusesAReservedDeviceName) {
    ExpectRefused(AdmitExistingPath(roots_, Wire(out_) + "\\NUL", AgentPathKind::File),
                  AgentPathRefusal::ReservedDeviceName);
    ExpectRefused(AdmitExistingPath(roots_, Wire(out_) + "\\con.txt", AgentPathKind::File),
                  AgentPathRefusal::ReservedDeviceName);
}

TEST_F(AgentPathsTest, RefusesAnAlternateDataStream) {
    ExpectRefused(AdmitExistingPath(roots_, Wire(out_ / "note.txt") + ":hidden", AgentPathKind::File),
                  AgentPathRefusal::ColonAfterDrive);
}

TEST_F(AgentPathsTest, RefusesARelativePath) {
    ExpectRefused(AdmitExistingPath(roots_, "note.txt", AgentPathKind::File), AgentPathRefusal::NotAbsolute);
    ExpectRefused(AdmitExistingPath(roots_, "", AgentPathKind::File), AgentPathRefusal::Empty);
}

TEST_F(AgentPathsTest, RefusesAMissingFileAndCarriesTheWin32Code) {
    const AgentPathAnswer answer = Admit(out_ / "missing.txt", AgentPathKind::File);
    ExpectRefused(answer, AgentPathRefusal::OpenFailed);
    EXPECT_EQ(answer.win32, ERROR_FILE_NOT_FOUND);
}

TEST_F(AgentPathsTest, RefusesWhenTheTargetIsTheWrongKind) {
    ExpectRefused(Admit(out_ / "note.txt", AgentPathKind::Folder), AgentPathRefusal::NotAFolder);
    ExpectRefused(Admit(out_ / "sub", AgentPathKind::File), AgentPathRefusal::NotAFile);
}

TEST_F(AgentPathsTest, AdmitsAPathWrittenWithForwardSlashes) {
    // "/" and "\" are the same separator to Win32, so normalizing them changes which object the path names and is not
    // a clamp. A trailing separator names the same folder, which is why it is dropped rather than refused.
    const AgentPathAnswer answer = AdmitExistingPath(roots_, Wire(out_) + "/note.txt", AgentPathKind::File);
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(out_ / "note.txt"));
    const AgentPathAnswer folder = AdmitExistingPath(roots_, Wire(out_) + "\\", AgentPathKind::Folder);
    ASSERT_TRUE(folder.ok()) << AgentPathRefusalName(folder.refusal);
    EXPECT_EQ(folder.canonical, CanonicalInTest(out_));
}

TEST_F(AgentPathsTest, AdmitsANewNameInsideARootWithoutTouchingIt) {
    const AgentPathAnswer answer = AdmitNewPath(roots_, Wire(out_ / "new.txt"));
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(out_) + L"\\new.txt");
    // The name does not exist yet and that is not a refusal: a rename's destination is admitted by its folder.
    EXPECT_EQ(GetFileAttributesW(answer.canonical.c_str()), INVALID_FILE_ATTRIBUTES);
}

TEST_F(AgentPathsTest, RefusesANewNameOutsideARootOrWithoutAName) {
    ExpectRefused(AdmitNewPath(roots_, Wire(outside_ / "new.txt")), AgentPathRefusal::OutsideRoots);
    ExpectRefused(AdmitNewPath(roots_, Wire(evil_ / "new.txt")), AgentPathRefusal::OutsideRoots);
    ExpectRefused(AdmitNewPath(roots_, Wire(out_ / ".." / "new.txt")), AgentPathRefusal::ParentSegment);
    ExpectRefused(AdmitNewPath(roots_, Wire(out_) + "\\"), AgentPathRefusal::NoLeafName);
    ExpectRefused(AdmitNewPath(roots_, Wire(out_ / "link-out" / "new.txt")), AgentPathRefusal::ReparsePoint);
}

TEST_F(AgentPathsTest, RefusesAMixedSeparatorDestinationWhoseFolderIsAJunction) {
    // "<out>\link-out/new.txt" is one leaf only to a split that looks at backslashes alone. Win32 treats "/" as a
    // separator and MoveFileExW normalizes it, so the folder actually written to is "<out>\link-out" - a junction out
    // of the root that the admitted folder "<out>" never covered. The split therefore runs on the normalized text the
    // rules ran on, and the link is what this answer names.
    ExpectRefused(AdmitNewPath(roots_, Wire(out_ / "link-out") + "/new.txt"), AgentPathRefusal::ReparsePoint);
    // The same destination with backslashes is refused identically, so the separator is not what decides it.
    ExpectRefused(AdmitNewPath(roots_, Wire(out_ / "link-out") + "\\new.txt"), AgentPathRefusal::ReparsePoint);
    // A real folder spelled with a mixed separator is admitted under its canonical spelling with the leaf kept whole:
    // the fix must not turn the name away.
    const AgentPathAnswer admitted = AdmitNewPath(roots_, Wire(out_ / "sub") + "/new.txt");
    ASSERT_TRUE(admitted.ok()) << AgentPathRefusalName(admitted.refusal);
    EXPECT_EQ(admitted.canonical, CanonicalInTest(out_ / "sub") + L"\\new.txt");
}

TEST_F(AgentPathsTest, AnswersAForwardSlashDestinationAtADriveRoot) {
    // "C:/new.txt" carries no backslash at all, so a split that looks only for backslashes finds no boundary and
    // answers "the path ends in a separator" for a path that does not end in one. The drive root is the folder here
    // and the name is the leaf.
    const std::wstring base = base_.wstring();
    if (base.size() < 3 || base[1] != L':' || base[2] != L'\\')
        GTEST_SKIP() << "the temporary folder is not on a drive, so no drive root names it";
    const std::wstring drive_root = base.substr(0, 3);
    AgentRoots drive;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    ASSERT_TRUE(drive.Add(drive_root, refusal)) << AgentPathRefusalName(refusal);
    std::string wire;
    ASSERT_TRUE(WideToUtf8(drive_root.substr(0, 2) + L"/ce-agent-new-name.txt", wire));
    const AgentPathAnswer answer = AdmitNewPath(drive, wire);
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(std::filesystem::path(drive_root)) + L"ce-agent-new-name.txt");
    // The neighbouring rule still holds: a drive root with nothing after it has no name to give.
    ExpectRefused(AdmitNewPath(drive, Wire(std::filesystem::path(drive_root))), AgentPathRefusal::NoLeafName);
}

TEST_F(AgentPathsTest, RefusesAComponentLongerThanANameCanBe) {
    // No text rule refuses a 300-unit component: the name rules have nothing to say about length. The file system
    // does, and its refusal is the answer - with the code that says so, and never a clamp or an empty success.
    const std::filesystem::path long_name = out_ / std::wstring(300, L'a');
    const AgentPathAnswer answer = Admit(long_name, AgentPathKind::File);
    ExpectRefused(answer, AgentPathRefusal::OpenFailed);
    EXPECT_NE(answer.win32, 0u);
}

TEST_F(AgentPathsTest, AdmitsADifferentlyCasedSpellingOfARootAndOfAFile) {
    // Windows resolves both names without regard to case, so the confinement compares the kernel's path with the root
    // ordinally and without case. This row is what fails if CompareStringOrdinal is ever replaced by a case-sensitive
    // compare - the file stops matching - or by a locale-aware one, where the answer would depend on the system's
    // collation rather than on the names.
    const std::string file = Wire(out_ / "note.txt");
    const AgentPathAnswer answer = AdmitExistingPath(roots_, UppercaseAscii(file), AgentPathKind::File);
    ASSERT_TRUE(answer.ok()) << AgentPathRefusalName(answer.refusal);
    EXPECT_EQ(answer.canonical, CanonicalInTest(out_ / "note.txt"));
    // The root comparison on its own, with the stored root's own spelling lowercased: still the same folder, and a
    // folder that only shares the text is still not it.
    const std::wstring canonical_root = CanonicalInTest(out_);
    ASSERT_FALSE(canonical_root.empty());
    EXPECT_TRUE(roots_.Contains(canonical_root));
    EXPECT_TRUE(roots_.Contains(LowercaseAscii(canonical_root)));
    EXPECT_FALSE(roots_.Contains(LowercaseAscii(canonical_root) + L"-evil"));
}

TEST_F(AgentPathsTest, ResolvesAPickedFolderWithoutRootConfinement) {
    // The picker exists to change the settings the roots come from, so its answer is canonicalized but not confined.
    const AgentPathAnswer picked = ResolvePickedFolder(outside_.wstring());
    ASSERT_TRUE(picked.ok()) << AgentPathRefusalName(picked.refusal);
    EXPECT_EQ(picked.canonical, CanonicalInTest(outside_));
    // A link is still refused, because the page must never be handed a spelling that means something else later.
    const AgentPathAnswer linked = ResolvePickedFolder((out_ / "link-out").wstring());
    EXPECT_EQ(linked.refusal, AgentPathRefusal::ReparsePoint);
}

TEST_F(AgentPathsTest, RefusesARootThatIsAFileOrALink) {
    AgentRoots roots;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    EXPECT_FALSE(roots.Add((out_ / "note.txt").wstring(), refusal));
    EXPECT_EQ(refusal, AgentPathRefusal::NotAFolder);
    EXPECT_FALSE(roots.Add((out_ / "link-in").wstring(), refusal));
    EXPECT_EQ(refusal, AgentPathRefusal::ReparsePoint);
    EXPECT_TRUE(roots.empty());
}

TEST_F(AgentPathsTest, KeepsOneCopyOfARepeatedRoot) {
    AgentRoots roots;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    ASSERT_TRUE(roots.Add(out_.wstring(), refusal));
    ASSERT_TRUE(roots.Add(out_.wstring() + L"\\", refusal));
    EXPECT_EQ(roots.size(), 1u);
    EXPECT_TRUE(roots.Contains(CanonicalInTest(out_)));
    EXPECT_FALSE(roots.Contains(CanonicalInTest(outside_)));
}

TEST_F(AgentPathsTest, KeepsTheRootsItCanResolveAndReportsTheRest) {
    // The tray hands the settings folders over on the launch line and the agent re-resolves them itself. A value it
    // cannot resolve is dropped and reported, never admitted as text, because a request under a dropped folder must be
    // refused with a sentence instead of being served against a spelling nobody resolved.
    AgentRoots roots;
    std::vector<AgentRootArgument> refused;
    AddAgentRoots({Wire(out_), Wire(videos_), Wire(outside_ / "missing"), Wire(out_ / "note.txt"),
                   Wire(out_ / "link-in"), "\\\\localhost\\share", "\xFF\xFE"},
                  roots, refused);
    EXPECT_EQ(roots.size(), 2u);
    ASSERT_EQ(refused.size(), 5u);
    EXPECT_EQ(refused[0].refusal, AgentPathRefusal::OpenFailed);
    EXPECT_TRUE(refused[0].deferred) << "a folder that does not exist yet is kept for when it does";
    EXPECT_FALSE(refused[1].deferred);
    EXPECT_EQ(refused[1].refusal, AgentPathRefusal::NotAFolder);
    EXPECT_EQ(refused[2].refusal, AgentPathRefusal::ReparsePoint);
    EXPECT_EQ(refused[3].refusal, AgentPathRefusal::None);
    EXPECT_TRUE(refused[3].deferred) << "a share is resolved by the first path that asks for it";
    EXPECT_EQ(refused[4].refusal, AgentPathRefusal::Empty);
    EXPECT_EQ(refused[4].text, "\xFF\xFE");
}

TEST_F(AgentPathsTest, ADeferredRootAdmitsNothingUntilTheFolderExists) {
    // The runtime creates the recordings folder with the first recording and the benchmarks folder with the first
    // report, after the agent started: such a root is kept as a deferred one and resolved through its own handle the
    // first time an admission needs it, so a report written later is listed in the same session.
    AgentRoots roots;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    bool deferred = false;
    const std::filesystem::path later = outside_ / "benchmarks";
    EXPECT_FALSE(roots.Add(later.wstring(), refusal, &deferred));
    EXPECT_EQ(refusal, AgentPathRefusal::OpenFailed);
    EXPECT_TRUE(deferred);
    EXPECT_FALSE(roots.empty()) << "a session whose only root is deferred is not a session without roots";
    EXPECT_EQ(roots.size(), 0u);
    EXPECT_EQ(roots.deferred(), 1u);
    const AgentPathAnswer missing = AdmitExistingPath(roots, Wire(later), AgentPathKind::Folder);
    ExpectRefused(missing, AgentPathRefusal::OpenFailed);
    EXPECT_TRUE(missing.missing());
    // A path elsewhere is still refused while the root is deferred, and asking does not admit the root's spelling.
    ExpectRefused(AdmitExistingPath(roots, Wire(outside_ / "secret.txt"), AgentPathKind::File),
                  AgentPathRefusal::OutsideRoots);
    EXPECT_EQ(roots.deferred(), 1u);

    ASSERT_TRUE(std::filesystem::create_directories(later));
    ASSERT_TRUE(WriteBytes(later / "run.html", "report"));
    // Copies share the admission: the file operations and the thumbnail body each hold one.
    const AgentRoots copy = roots;
    const AgentPathAnswer report = AdmitExistingPath(copy, Wire(later / "run.html"), AgentPathKind::File);
    ASSERT_TRUE(report.ok()) << AgentPathRefusalName(report.refusal);
    EXPECT_EQ(roots.size(), 1u);
    EXPECT_EQ(roots.deferred(), 0u);
    ExpectRefused(AdmitExistingPath(roots, Wire(outside_ / "secret.txt"), AgentPathKind::File),
                  AgentPathRefusal::OutsideRoots);
}

TEST_F(AgentPathsTest, ADeferredRootThatAppearsAsALinkIsNeverAdmitted) {
    // A junction put at the deferred spelling resolves through a reparse point: refused exactly as a launch-time root
    // would be, and dropped for good rather than retried.
    AgentRoots roots;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    bool deferred = false;
    const std::filesystem::path later = out_ / "later";
    EXPECT_FALSE(roots.Add(later.wstring(), refusal, &deferred));
    ASSERT_TRUE(deferred);
    // MakeJunction turns an empty folder into the junction, so the folder appears first, the way a person would make it.
    ASSERT_TRUE(std::filesystem::create_directories(later));
    DWORD junctionError = ERROR_SUCCESS;
    ASSERT_TRUE(MakeJunction(later, outside_, &junctionError)) << "Win32 error " << junctionError;
    ExpectRefused(AdmitExistingPath(roots, Wire(outside_ / "secret.txt"), AgentPathKind::File),
                  AgentPathRefusal::OutsideRoots);
    EXPECT_EQ(roots.size(), 0u);
    EXPECT_EQ(roots.deferred(), 0u);
}

TEST(AgentPathRefusalTest, EveryRefusalIsNamedAndCarriesASentence) {
    // The page renders the sentence and the log prints the name, so neither may be missing for any value a refusal can
    // take. None is the only value without a sentence, because nothing was refused.
    const AgentPathRefusal refusals[] = {
        AgentPathRefusal::None,
        AgentPathRefusal::Empty,
        AgentPathRefusal::NotAbsolute,
        AgentPathRefusal::Unc,
        AgentPathRefusal::NoShare,
        AgentPathRefusal::DevicePrefix,
        AgentPathRefusal::ParentSegment,
        AgentPathRefusal::CurrentSegment,
        AgentPathRefusal::TrailingDotOrSpace,
        AgentPathRefusal::ColonAfterDrive,
        AgentPathRefusal::ReservedDeviceName,
        AgentPathRefusal::TooLong,
        AgentPathRefusal::NoRoots,
        AgentPathRefusal::OutsideRoots,
        AgentPathRefusal::ReparsePoint,
        AgentPathRefusal::NotAFile,
        AgentPathRefusal::NotAFolder,
        AgentPathRefusal::OpenFailed,
        AgentPathRefusal::NoCanonicalName,
        AgentPathRefusal::NoLeafName,
    };
    for (const AgentPathRefusal refusal : refusals) {
        EXPECT_STRNE(AgentPathRefusalName(refusal), "");
        EXPECT_STRNE(AgentPathRefusalName(refusal), "unknown");
        if (refusal == AgentPathRefusal::None)
            EXPECT_STREQ(AgentPathRefusalSentence(refusal), "");
        else
            EXPECT_STRNE(AgentPathRefusalSentence(refusal), "");
    }
}

TEST(AgentPathRefusalTest, RefusesAPathLongerThanWindowsCanAddress) {
    std::wstring text = L"C:\\";
    text.append(33000, L'a');
    EXPECT_EQ(CheckWirePath(text), AgentPathRefusal::TooLong);
}

TEST(AgentPathTextTest, ConvertsTheWiresTextInBothDirections) {
    const std::string text = "C:\\Folder with space\\umlaut-\xC3\xA4.txt";
    std::wstring wide;
    ASSERT_TRUE(Utf8ToWide(text, wide));
    std::string back;
    ASSERT_TRUE(WideToUtf8(wide, back));
    EXPECT_EQ(back, text);
    // Bytes that are not UTF-8 are refused rather than replaced: a replaced byte would name a different file.
    std::wstring broken;
    EXPECT_FALSE(Utf8ToWide("\xFF\xFE", broken));
    EXPECT_TRUE(broken.empty());
}

}  // namespace
