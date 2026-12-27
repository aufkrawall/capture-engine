// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The seven file operations of the desktop-user agent (llm-wiki/webui.md, slice 1C item 4) over a temporary folder tree
// the test owns. The four steps that need the shell - recycle, reveal, open_external and the folder picker - are
// injected, so every row here tests the decision the op takes: which canonical path it hands to the shell, whether it
// refuses without calling it at all, and (for open_external, whose shell step resolves what it is given) whether the
// thing it was handed is a shortcut that could lead outside the roots.
#include "frontend/agent/agent_file_ops.h"
#include "tests/running_test_folder.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentFileOps;
using ce::frontend::agent::AgentFileOpsDefaults;
using ce::frontend::agent::AgentFileOpsOptions;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentOpName;
using ce::frontend::agent::AgentPathRefusal;
using ce::frontend::agent::AgentPathRefusalName;
using ce::frontend::agent::AgentRoots;
using ce::frontend::agent::AgentService;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::EncodeAgentFrame;
using ce::frontend::agent::kMaxFolderPageEntries;
using ce::frontend::agent::kMaxOpenFileLeases;
using ce::frontend::agent::PickTarget;
using ce::frontend::agent::ResolvePickedFolder;
using ce::frontend::agent::WideToUtf8;

AgentFrame Request(AgentOp op, std::vector<int64_t> fields, std::vector<std::string> strings) {
    AgentFrame frame;
    frame.request_id = 11;
    frame.op = op;
    frame.status = AgentStatus::Ok;
    frame.fields = std::move(fields);
    frame.strings = std::move(strings);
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

// The reply must be a frame the agent can actually send: a status and a shape the codec accepts for this direction.
// This is what catches a handler that built a reply its own op table refuses, which this project has paid for once.
void ExpectOk(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    std::string bytes;
    ce::frontend::agent::AgentCodecError error = ce::frontend::agent::AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, ce::frontend::agent::AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

void ExpectRefused(const AgentFrame& reply, std::string_view sentence_part = {}) {
    EXPECT_EQ(reply.status, AgentStatus::Refused);
    ASSERT_EQ(reply.strings.size(), 1u);
    // The one code a refusal of these ops carries is NotFound, for a target that does not exist.
    ASSERT_TRUE(reply.fields.empty() || (reply.fields.size() == 1 &&
                                         ce::frontend::agent::AgentRefusalCodeOf(reply) ==
                                             ce::frontend::agent::AgentRefusalCode::NotFound));
    EXPECT_FALSE(reply.strings[0].empty());
    if (!sentence_part.empty())
        EXPECT_NE(reply.strings[0].find(sentence_part), std::string::npos) << reply.strings[0];
    std::string bytes;
    ce::frontend::agent::AgentCodecError error = ce::frontend::agent::AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, ce::frontend::agent::AgentDirection::Response, bytes, error))
        << ce::frontend::agent::AgentCodecErrorName(error);
}

bool HandleIsOpen(int64_t value) {
    LARGE_INTEGER size = {};
    const HANDLE handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value));
    return GetFileSizeEx(handle, &size) != FALSE;
}

// The tree: "<base>/out" is the only root and "<base>/outside" is a real folder outside it. Every expectation is
// built from the root's canonical spelling, because %TEMP% may itself be reached through a short name or a link and a
// test that compared the tree's own spelling would be checking the machine, not the code.
class AgentFileOpsTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Leave room under MAX_PATH for the 100-character stems in the full-page test, also
        // below build/stages/sanitize/tmp in a nested worktree. The PID and test hash stay.
        base_ = ce::test_support::RunningTestFolder("afo");
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        out_ = base_ / "out";
        outside_ = base_ / "outside";
        for (const std::filesystem::path& folder : {out_, outside_, out_ / "sub"})
            ASSERT_TRUE(std::filesystem::create_directories(folder));
        ASSERT_TRUE(WriteBytes(out_ / "note.txt", "hello"));
        ASSERT_TRUE(WriteBytes(out_ / "sub" / "inner.txt", "inner"));
        ASSERT_TRUE(WriteBytes(outside_ / "secret.txt", "secret"));
        AgentPathRefusal refusal = AgentPathRefusal::None;
        ASSERT_TRUE(roots_.Add(out_.wstring(), refusal)) << AgentPathRefusalName(refusal);
        // The canonical spelling of the tree, asked for once and used by every expectation below.
        const auto base_answer = ResolvePickedFolder(base_.wstring());
        ASSERT_TRUE(base_answer.ok()) << AgentPathRefusalName(base_answer.refusal);
        canonical_base_ = base_answer.canonical;
        canonical_out_ = canonical_base_ + L"\\out";
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    // The wire text of a path under the root as the confinement reports it, which is what every reply carries.
    std::string ExpectedWire(const std::wstring& relative) const {
        std::wstring text = canonical_out_;
        if (!relative.empty())
            text += L"\\" + relative;
        std::string wire;
        WideToUtf8(text, wire);
        return wire;
    }

    // The ops with every shell step replaced by the recording double below.
    std::unique_ptr<AgentFileOps> MakeOps() {
        AgentFileOpsOptions options;
        options.roots = roots_;
        options.recycle = [this](const std::wstring& path, std::string& why) {
            recycle_calls.push_back(path);
            if (recycle_result)
                return true;
            why = recycle_why;
            return false;
        };
        options.reveal = [this](const std::wstring& path, std::string& why) {
            reveal_calls.push_back(path);
            if (reveal_result)
                return true;
            why = reveal_why;
            return false;
        };
        options.open_external = [this](const std::wstring& path, std::string& why) {
            open_calls.push_back(path);
            if (open_result)
                return true;
            why = open_why;
            return false;
        };
        options.pick = [this](PickTarget target, const std::wstring& start, std::wstring& chosen, std::string& why) {
            pick_targets.push_back(target);
            pick_starts.push_back(start);
            if (!pick_result) {
                why = pick_why;
                return false;
            }
            chosen = picked;
            return true;
        };
        options.log = [this](int32_t, const std::string& line) { log_lines.push_back(line); };
        return std::make_unique<AgentFileOps>(std::move(options));
    }

    std::filesystem::path base_;
    std::filesystem::path out_;
    std::filesystem::path outside_;
    std::wstring canonical_base_;
    std::wstring canonical_out_;
    AgentRoots roots_;
    std::vector<std::wstring> recycle_calls;
    std::vector<std::wstring> reveal_calls;
    std::vector<std::wstring> open_calls;
    std::vector<PickTarget> pick_targets;
    std::vector<std::wstring> pick_starts;
    std::vector<std::string> log_lines;
    bool recycle_result = true;
    bool reveal_result = true;
    bool open_result = true;
    bool pick_result = true;
    std::string recycle_why = "the recycle bin is not available";
    std::string reveal_why = "Explorer is not running";
    std::string open_why = "Windows could not open the file (shell error 31).";
    std::string pick_why = "the folder picker could not be created";
    std::wstring picked;
};

TEST_F(AgentFileOpsTest, OpenForReadAnswersWithALeaseTheTrayCanDuplicate) {
    const auto ops = MakeOps();
    const AgentFrame reply = ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(out_ / "note.txt")}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 2u);
    ASSERT_EQ(reply.strings.size(), 2u);
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"note.txt"));
    EXPECT_EQ(reply.strings[1], "text/plain; charset=utf-8");
    // The reply carries a handle that is live in this process - the test is the agent here - and the size is the
    // file's, so the tray could read it without a second open.
    EXPECT_TRUE(HandleIsOpen(reply.fields[0]));
    LARGE_INTEGER size = {};
    ASSERT_TRUE(GetFileSizeEx(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(reply.fields[0])), &size));
    EXPECT_EQ(size.QuadPart, 5);
    EXPECT_GT(reply.fields[1], 0);  // the last write time, in Unix milliseconds
}

TEST_F(AgentFileOpsTest, OpenForReadKeepsOnlyTheNewestLeases) {
    const auto ops = MakeOps();
    std::vector<int64_t> values;
    for (int index = 0; index < static_cast<int>(kMaxOpenFileLeases) + 1; ++index) {
        const std::filesystem::path file = out_ / ("lease" + std::to_string(index) + ".txt");
        ASSERT_TRUE(WriteBytes(file, "x"));
        const AgentFrame reply = ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(file)}));
        ExpectOk(reply);
        values.push_back(reply.fields[0]);
    }
    // The oldest lease is released once one more arrives, so a page cannot use this op to park handles in a process
    // whose job object caps its memory. A closed value may be handed out again, so the count of distinct live values is
    // what is asserted and not "the first value is dead".
    size_t live = 0;
    for (size_t left = 0; left < values.size(); ++left) {
        bool duplicate = false;
        for (size_t right = 0; right < left && !duplicate; ++right)
            duplicate = values[right] == values[left];
        if (!duplicate && HandleIsOpen(values[left]))
            ++live;
    }
    EXPECT_EQ(live, kMaxOpenFileLeases);
}

TEST_F(AgentFileOpsTest, OpenForReadRefusesWhatTheConfinementRefuses) {
    const auto ops = MakeOps();
    ExpectRefused(ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(outside_ / "secret.txt")})),
                  "not inside one of the folders");
    ExpectRefused(
        ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(out_ / ".." / "outside" / "secret.txt")})),
        "climbs out of its folder");
    ExpectRefused(ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {"\\\\localhost\\share\\x.txt"})),
                  "not inside");
    ExpectRefused(ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(out_ / "note.txt.")})),
                  "ending in a dot");
    ExpectRefused(ops->OpenForRead(Request(AgentOp::OpenForRead, {0}, {Wire(out_ / "sub")})), "is a folder");
    // The refusal is a status the page renders and a sentence it prints; the log carries the stable rule name instead.
    ASSERT_FALSE(log_lines.empty());
    EXPECT_NE(log_lines[0].find("open_for_read refused: outside_roots"), std::string::npos) << log_lines[0];
}

TEST_F(AgentFileOpsTest, OpenForReadRefusesAnOpenFlagItDoesNotPerform) {
    const auto ops = MakeOps();
    ExpectRefused(ops->OpenForRead(Request(AgentOp::OpenForRead, {7}, {Wire(out_ / "note.txt")})), "no open flags");
    EXPECT_TRUE(log_lines.empty() || log_lines[0].find("flags") != std::string::npos);
}

// One list_folder record, read the way every route reads it, with the write time the listing must now carry: a file
// or a folder this test just made was written after 1970, so 0 here means the time was dropped.
// Files of one age, so a listing orders them by name.
void WriteFilesOfOneAge(const std::filesystem::path& folder, std::initializer_list<const char*> names) {
    const auto age = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
    for (const char* name : names) {
        ASSERT_TRUE(WriteBytes(folder / name, "abc"));
        std::error_code error;
        std::filesystem::last_write_time(folder / name, age, error);
        ASSERT_FALSE(error) << error.message();
    }
}

void ExpectEntry(const std::string& record, const char* name, uint64_t size, bool file) {
    ce::frontend::agent::AgentListEntry entry;
    ASSERT_TRUE(ce::frontend::agent::ReadListEntryRecord(record, entry)) << record;
    EXPECT_EQ(entry.name, name);
    EXPECT_EQ(entry.size, size);
    EXPECT_EQ(entry.file, file);
    EXPECT_GT(entry.modified_unix_ms, 0) << record;
}

TEST_F(AgentFileOpsTest, ListFolderPagesTheEntriesInAStableOrder) {
    // The fixture's own items are removed first, so the page below is exactly the six entries this test creates.
    std::error_code ignored;
    std::filesystem::remove(out_ / "note.txt", ignored);
    std::filesystem::remove_all(out_ / "sub", ignored);
    WriteFilesOfOneAge(out_, {"a.txt", "b.txt", "c.txt"});
    for (const char* name : {"delta", "echo", "foxtrot"})
        ASSERT_TRUE(std::filesystem::create_directories(out_ / name));
    const auto ops = MakeOps();
    const AgentFrame first = ops->ListFolder(Request(AgentOp::ListFolder, {0, 4}, {Wire(out_)}));
    ExpectOk(first);
    ASSERT_EQ(first.fields.size(), 3u);
    EXPECT_EQ(first.fields[1], 4);
    EXPECT_EQ(first.fields[2], 1);
    ASSERT_EQ(first.strings.size(), 5u);  // the folder and four entries
    EXPECT_EQ(first.strings[0], ExpectedWire(L""));
    ExpectEntry(first.strings[1], "a.txt", 3, true);
    ExpectEntry(first.strings[2], "b.txt", 3, true);
    ExpectEntry(first.strings[3], "c.txt", 3, true);
    ExpectEntry(first.strings[4], "delta", 0, false);
    EXPECT_GT(first.fields[0], 0);

    const AgentFrame second = ops->ListFolder(Request(AgentOp::ListFolder, {first.fields[0], 4}, {Wire(out_)}));
    ExpectOk(second);
    EXPECT_EQ(second.fields[0], 0);  // no more pages
    EXPECT_EQ(second.fields[1], 2);
    EXPECT_EQ(second.fields[2], 0);
    ASSERT_EQ(second.strings.size(), 3u);
    ExpectEntry(second.strings[1], "echo", 0, false);
    ExpectEntry(second.strings[2], "foxtrot", 0, false);
    // The folder's own string is a path and never a record, and a folder entry carries size 0 because its recursive
    // size is a scan nobody asked for.
    EXPECT_EQ(second.strings[0].find('|'), std::string::npos);
}

TEST_F(AgentFileOpsTest, ListFolderHandsOutAFullPageThatFitsOneFrame) {
    // A library of thousands of files is listed page by page, so a page has to be large and still a frame the pipe
    // carries. Revert: pages of 15 entries, and a library that ended after 16 of them.
    const std::filesystem::path many = out_ / "many";
    ASSERT_TRUE(std::filesystem::create_directories(many));
    const std::string stem(100, 'n');  // long names, inside MAX_PATH below the temporary folder
    const auto longest = many / (stem + std::to_string(kMaxFolderPageEntries) + ".mp4");
    ASSERT_LT(longest.native().size(), static_cast<size_t>(MAX_PATH));
    for (int64_t index = 0; index <= kMaxFolderPageEntries; ++index)
        ASSERT_TRUE(WriteBytes(many / (stem + std::to_string(index) + ".mp4"), "x"));
    const auto ops = MakeOps();
    const AgentFrame first =
        ops->ListFolder(Request(AgentOp::ListFolder, {0, kMaxFolderPageEntries}, {Wire(many)}));
    ExpectOk(first);
    EXPECT_EQ(first.fields[1], kMaxFolderPageEntries);
    EXPECT_EQ(first.fields[2], 1);
    const AgentFrame second =
        ops->ListFolder(Request(AgentOp::ListFolder, {first.fields[0], kMaxFolderPageEntries}, {Wire(many)}));
    ExpectOk(second);
    EXPECT_EQ(second.fields[1], 1);
    EXPECT_EQ(second.fields[2], 0);
}

TEST_F(AgentFileOpsTest, ListFolderStartsWithTheNewestFile) {
    // Callers read a bounded number of pages, so the first page has to hold the files a person looks for.
    const auto age = [this](const char* name, int64_t days) {
        ASSERT_TRUE(WriteBytes(out_ / name, "abc"));
        std::error_code error;
        std::filesystem::last_write_time(
            out_ / name, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * days), error);
        ASSERT_FALSE(error) << error.message();
    };
    age("a-old.txt", 30);
    age("z-new.txt", 1);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ListFolder(Request(AgentOp::ListFolder, {0, 8}, {Wire(out_)}));
    ExpectOk(reply);
    ASSERT_GE(reply.strings.size(), 5u);  // the folder, note.txt written just now, the two above and the sub folder
    ExpectEntry(reply.strings[2], "z-new.txt", 3, true);
    ExpectEntry(reply.strings[3], "a-old.txt", 3, true);
    ExpectEntry(reply.strings[4], "sub", 0, false);
}

TEST_F(AgentFileOpsTest, AFileThatAppearsDuringAWalkDoesNotShiftItsPages) {
    std::error_code ignored;
    std::filesystem::remove(out_ / "note.txt", ignored);
    std::filesystem::remove_all(out_ / "sub", ignored);
    WriteFilesOfOneAge(out_, {"b.txt", "c.txt", "d.txt"});
    const auto ops = MakeOps();
    const AgentFrame first = ops->ListFolder(Request(AgentOp::ListFolder, {0, 2}, {Wire(out_)}));
    ExpectOk(first);
    ASSERT_EQ(first.fields[2], 1);
    // A newer file sorts first: a second reading of the folder would put "c.txt" on both pages.
    ASSERT_TRUE(WriteBytes(out_ / "a.txt", "abc"));
    const AgentFrame second = ops->ListFolder(Request(AgentOp::ListFolder, {first.fields[0], 2}, {Wire(out_)}));
    ExpectOk(second);
    ASSERT_EQ(second.strings.size(), 2u);
    ExpectEntry(second.strings[1], "d.txt", 3, true);
    // The next walk reads the folder again.
    const AgentFrame again = ops->ListFolder(Request(AgentOp::ListFolder, {0, 8}, {Wire(out_)}));
    ExpectOk(again);
    ASSERT_EQ(again.strings.size(), 5u);
    ExpectEntry(again.strings[1], "a.txt", 3, true);
}

TEST_F(AgentFileOpsTest, ListFolderCarriesEachEntrysOwnWriteTime) {
    std::error_code ignored;
    std::filesystem::remove(out_ / "note.txt", ignored);
    std::filesystem::remove_all(out_ / "sub", ignored);
    ASSERT_TRUE(WriteBytes(out_ / "old.txt", "abc"));
    // A write time set to a known instant, so the record is checked against a value and not against "recent".
    const HANDLE handle = CreateFileW((out_ / "old.txt").c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    constexpr int64_t kUnixMs = 1765012345000;  // 2025-12-06T09:12:25Z
    const uint64_t ticks = static_cast<uint64_t>(kUnixMs) * 10000ull + 116444736000000000ull;
    FILETIME written = {static_cast<DWORD>(ticks & 0xFFFFFFFFu), static_cast<DWORD>(ticks >> 32)};
    ASSERT_TRUE(SetFileTime(handle, nullptr, nullptr, &written));
    CloseHandle(handle);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ListFolder(Request(AgentOp::ListFolder, {0, 4}, {Wire(out_)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 2u);
    ce::frontend::agent::AgentListEntry entry;
    ASSERT_TRUE(ce::frontend::agent::ReadListEntryRecord(reply.strings[1], entry)) << reply.strings[1];
    EXPECT_EQ(entry.name, "old.txt");
    EXPECT_EQ(entry.modified_unix_ms, kUnixMs);
}

TEST_F(AgentFileOpsTest, ListFolderNamesAMissingFolderSoAPageCanShowItEmpty) {
    // Nothing stands at the path yet (the runtime creates the benchmarks folder with its first report): the refusal
    // carries NotFound, which the Benchmarks route answers as an empty list rather than as Windows' error sentence.
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ListFolder(Request(AgentOp::ListFolder, {0, 4}, {Wire(out_ / "not-yet")}));
    ASSERT_EQ(reply.status, ce::frontend::agent::AgentStatus::Refused);
    EXPECT_EQ(ce::frontend::agent::AgentRefusalCodeOf(reply), ce::frontend::agent::AgentRefusalCode::NotFound);
    // Any other refusal keeps no code: a folder outside the roots is not "empty".
    const AgentFrame outside = ops->ListFolder(Request(AgentOp::ListFolder, {0, 4}, {Wire(outside_)}));
    ASSERT_EQ(outside.status, ce::frontend::agent::AgentStatus::Refused);
    EXPECT_EQ(ce::frontend::agent::AgentRefusalCodeOf(outside), ce::frontend::agent::AgentRefusalCode::None);
}

TEST_F(AgentFileOpsTest, ListFolderRefusesWhatItCannotCarryOrAdmit) {
    const auto ops = MakeOps();
    ExpectRefused(ops->ListFolder(Request(AgentOp::ListFolder, {0, 0}, {Wire(out_)})), "between 1 and");
    ExpectRefused(ops->ListFolder(Request(AgentOp::ListFolder, {0, kMaxFolderPageEntries + 1}, {Wire(out_)})),
                  "between 1 and");
    ExpectRefused(ops->ListFolder(Request(AgentOp::ListFolder, {-1, 1}, {Wire(out_)})), "never negative");
    ExpectRefused(ops->ListFolder(Request(AgentOp::ListFolder, {0, 2}, {Wire(out_ / "note.txt")})), "is a file");
    ExpectRefused(ops->ListFolder(Request(AgentOp::ListFolder, {0, 2}, {Wire(outside_)})), "not inside");
    // A cursor past the last entry is an empty last page, not a failure: the folder shrank between two requests.
    const AgentFrame reply = ops->ListFolder(Request(AgentOp::ListFolder, {99, 4}, {Wire(out_)}));
    ExpectOk(reply);
    EXPECT_EQ(reply.fields[0], 0);
    EXPECT_EQ(reply.fields[1], 0);
    EXPECT_EQ(reply.strings.size(), 1u);
}

TEST_F(AgentFileOpsTest, ListFolderLeavesOutOnlyTheEntryItCannotDescribe) {
    // A name carrying an unpaired surrogate cannot be written as UTF-8 at all, so the record for that entry cannot be
    // built. It is one entry and not the page: the rest of the folder still arrives, and the reply still encodes -
    // which is exactly what fails if the name is carried instead of left out. Creating the name is not possible on
    // every volume, so the row is skipped where Windows refuses it.
    // The name is built rather than written as a literal, so the compiler never has to validate the lone surrogate.
    std::wstring name = L"broken-";
    name.push_back(static_cast<wchar_t>(0xD800));
    name += L".txt";
    const std::filesystem::path broken = out_ / name;
    const HANDLE handle = CreateFileW(broken.c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        GTEST_SKIP() << "this volume refuses a name with an unpaired surrogate";
    CloseHandle(handle);
    const auto ops = MakeOps();
    const AgentFrame reply = ops->ListFolder(Request(AgentOp::ListFolder, {0, 8}, {Wire(out_)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 3u);
    // The fixture's own two entries, and the folder ends there: the entry that was left out still moved the cursor
    // past itself, so the page neither shortens what follows nor repeats it.
    EXPECT_EQ(reply.fields[1], 2);
    EXPECT_EQ(reply.fields[2], 0);
    ASSERT_EQ(reply.strings.size(), 3u);
    ExpectEntry(reply.strings[1], "note.txt", 5, true);
    ExpectEntry(reply.strings[2], "sub", 0, false);
}

TEST_F(AgentFileOpsTest, RenameMovesAnItemInsideARootAndAnswersItsNewPath) {
    const auto ops = MakeOps();
    const AgentFrame reply =
        ops->Rename(Request(AgentOp::Rename, {}, {Wire(out_ / "note.txt"), Wire(out_ / "renamed.txt")}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"renamed.txt"));
    EXPECT_FALSE(std::filesystem::exists(out_ / "note.txt"));
    EXPECT_TRUE(std::filesystem::exists(out_ / "renamed.txt"));
}

TEST_F(AgentFileOpsTest, RenameRefusesAStayOutsideTheRootsAndAnExistingName) {
    const auto ops = MakeOps();
    ExpectRefused(
        ops->Rename(Request(AgentOp::Rename, {}, {Wire(out_ / "note.txt"), Wire(outside_ / "moved.txt")})),
        "not inside one of the folders");
    ExpectRefused(ops->Rename(Request(AgentOp::Rename, {}, {Wire(out_ / "note.txt"), Wire(out_ / ".." / "moved.txt")})),
                  "climbs out of its folder");
    ASSERT_TRUE(WriteBytes(out_ / "existing.txt", "x"));
    ExpectRefused(
        ops->Rename(Request(AgentOp::Rename, {}, {Wire(out_ / "note.txt"), Wire(out_ / "existing.txt")})),
        "already exists");
    // Nothing was renamed by a refused request.
    EXPECT_TRUE(std::filesystem::exists(out_ / "note.txt"));
    EXPECT_FALSE(std::filesystem::exists(outside_ / "moved.txt"));
}

TEST_F(AgentFileOpsTest, RecycleHandsTheCanonicalPathToTheShellAndAnswersTheSize) {
    const auto ops = MakeOps();
    const AgentFrame reply = ops->Recycle(Request(AgentOp::Recycle, {}, {Wire(out_ / "note.txt")}));
    ExpectOk(reply);
    ASSERT_EQ(reply.fields.size(), 1u);
    EXPECT_EQ(reply.fields[0], 5);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"note.txt"));
    ASSERT_EQ(recycle_calls.size(), 1u);
    // The shell is given the path the kernel reported, never the text that arrived on the wire.
    EXPECT_EQ(recycle_calls[0], canonical_out_ + L"\\note.txt");
}

TEST_F(AgentFileOpsTest, RecycleRefusesWithoutCallingTheShell) {
    const auto ops = MakeOps();
    ExpectRefused(ops->Recycle(Request(AgentOp::Recycle, {}, {Wire(outside_ / "secret.txt")})), "not inside");
    ExpectRefused(ops->Recycle(Request(AgentOp::Recycle, {}, {Wire(out_ / "missing.txt")})),
                  "could not be opened");
    EXPECT_TRUE(recycle_calls.empty());
    EXPECT_TRUE(std::filesystem::exists(outside_ / "secret.txt"));
}

TEST_F(AgentFileOpsTest, RecycleReportsTheShellsRefusalInItsOwnWords) {
    const auto ops = MakeOps();
    recycle_result = false;
    const AgentFrame reply = ops->Recycle(Request(AgentOp::Recycle, {}, {Wire(out_ / "note.txt")}));
    ExpectRefused(reply, recycle_why);
    EXPECT_EQ(recycle_calls.size(), 1u);
}

TEST_F(AgentFileOpsTest, RevealHandsTheCanonicalPathToExplorer) {
    const auto ops = MakeOps();
    const AgentFrame reply = ops->Reveal(Request(AgentOp::Reveal, {}, {Wire(out_ / "sub" / "inner.txt")}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"sub\\inner.txt"));
    ASSERT_EQ(reveal_calls.size(), 1u);
    EXPECT_EQ(reveal_calls[0], canonical_out_ + L"\\sub\\inner.txt");
    reveal_result = false;
    ExpectRefused(ops->Reveal(Request(AgentOp::Reveal, {}, {Wire(out_ / "note.txt")})), reveal_why);
    ExpectRefused(ops->Reveal(Request(AgentOp::Reveal, {}, {Wire(outside_ / "secret.txt")})), "not inside");
    EXPECT_EQ(reveal_calls.size(), 2u);  // the refused path never reached Explorer
}

TEST_F(AgentFileOpsTest, OpenExternalHandsTheCanonicalPathToTheShellAssociation) {
    const auto ops = MakeOps();
    const AgentFrame reply = ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "sub" / "inner.txt")}));
    ExpectOk(reply);
    ASSERT_TRUE(reply.fields.empty());
    ASSERT_EQ(reply.strings.size(), 1u);
    // The answer is the path the shell was handed, not the text that arrived on the wire.
    EXPECT_EQ(reply.strings[0], ExpectedWire(L"sub\\inner.txt"));
    ASSERT_EQ(open_calls.size(), 1u);
    EXPECT_EQ(open_calls[0], canonical_out_ + L"\\sub\\inner.txt");
}

TEST_F(AgentFileOpsTest, OpenExternalRefusesWithoutReachingTheShell) {
    const auto ops = MakeOps();
    // A path the roots do not hold is the admission's answer and never the shell's: nothing outside the folders the
    // settings name is opened, and a missing file inside them is refused the same way before the call.
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(outside_ / "secret.txt")})), "not inside");
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "missing.txt")})),
                  "could not be opened");
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "note.txt.")})), "ending in a dot");
    // A folder is not a file the page offers to open: handed to the shell it would open an Explorer window instead.
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "sub")})), "is a folder");
    EXPECT_TRUE(open_calls.empty());
    // The shape: no path at all is this op's own sentence, and a request missing its string is refused before
    // admission.
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {})), "did not carry the path");
}

// A shortcut inside an admitted folder is refused rather than followed. The shell resolves a .lnk to whatever path its
// own content names - which is the one path the admission never saw - so opening one would be a way to hand a program a
// file outside the roots. Revert: dropping the check lets the shell resolve it, and the seam records a path this op was
// never asked about.
TEST_F(AgentFileOpsTest, OpenExternalRefusesAShortcutWithoutReachingTheShell) {
    const auto ops = MakeOps();
    ASSERT_TRUE(WriteBytes(out_ / "recording.lnk", "the content is a path the shell would follow"));
    ASSERT_TRUE(WriteBytes(out_ / "UPPER.LNK", "the extension is what the shell dispatches on, not its case"));
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "recording.lnk")})), "shortcut");
    ExpectRefused(ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "UPPER.LNK")})), "shortcut");
    EXPECT_TRUE(open_calls.empty()) << "a shortcut never reaches the shell association";
    // Every other extension is the shell's business: the same folder's own file is still handed over.
    const AgentFrame reply = ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "note.txt")}));
    ExpectOk(reply);
    ASSERT_EQ(open_calls.size(), 1u);
}

TEST_F(AgentFileOpsTest, OpenExternalReportsTheShellsRefusalInItsOwnWords) {
    const auto ops = MakeOps();
    open_result = false;
    const AgentFrame reply = ops->OpenExternal(Request(AgentOp::OpenExternal, {}, {Wire(out_ / "note.txt")}));
    ExpectRefused(reply, open_why);
    // The sentence is the shell's, with its code, and the path is not in it.
    EXPECT_NE(reply.strings[0].find("shell error 31"), std::string::npos) << reply.strings[0];
    EXPECT_TRUE(reply.strings[0].find("note.txt") == std::string::npos) << reply.strings[0];
    EXPECT_EQ(open_calls.size(), 1u);
}

TEST_F(AgentFileOpsTest, TheProductsSeamNamesTheShellsOwnErrorCode) {
    // The product's own step, without a double: the shell refuses a path that does not exist before it can start
    // anything, so the code in the sentence is pinned without opening a window on the machine running the tests. It is
    // the documented last error of ShellExecuteExW - the file was not found - and not whatever the thread held before.
    const auto options = AgentFileOpsDefaults(roots_);
    ASSERT_TRUE(static_cast<bool>(options.open_external));
    std::string why;
    SetLastError(ERROR_ACCESS_DENIED);
    EXPECT_FALSE(options.open_external((base_ / "gone.txt").wstring(), why));
    EXPECT_NE(why.find("(Win32 2)"), std::string::npos) << why;
    // The sentence names the shell's code and never the path it was handed.
    EXPECT_TRUE(why.find("gone.txt") == std::string::npos) << why;
}

TEST_F(AgentFileOpsTest, PickFolderOpensWhateverTheRowHeldBefore) {
    // Browse hands over the text of its row, which the person may just have typed: a folder the settings do not name
    // yet, one that does not exist, or no path at all. None of them may keep the dialog from opening.
    const auto ops = MakeOps();
    picked.clear();
    ExpectOk(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {Wire(outside_)})));
    ExpectOk(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {Wire(outside_ / "new" / "folder")})));
    ExpectOk(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {"Captures"})));
    ASSERT_EQ(pick_starts.size(), 3u);
    EXPECT_EQ(pick_starts[0], canonical_base_ + L"\\outside");
    EXPECT_EQ(pick_starts[1], canonical_base_ + L"\\outside");
    EXPECT_EQ(pick_starts[2], std::wstring());
}

TEST_F(AgentFileOpsTest, PickFolderAnswersTheChosenFolderCanonicalizedAndOutsideTheRoots) {
    const auto ops = MakeOps();
    picked = outside_.wstring();
    const AgentFrame reply = ops->PickFolder(Request(AgentOp::PickFolder, {0}, {Wire(out_)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 1u);
    // The person chose a folder this build does not own yet; that is the point of the op, so it is answered and not
    // confined, and it is answered as the resolved path rather than as the spelling the dialog returned.
    EXPECT_EQ(reply.strings[0], Wire(std::filesystem::path(canonical_base_ + L"\\outside")));
    ASSERT_EQ(pick_starts.size(), 1u);
    EXPECT_EQ(pick_starts[0], canonical_out_);
}

TEST_F(AgentFileOpsTest, PickFolderAnswersAnEmptyStringWhenThePersonCancels) {
    const auto ops = MakeOps();
    picked.clear();
    const AgentFrame reply = ops->PickFolder(Request(AgentOp::PickFolder, {0}, {Wire(out_)}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_TRUE(reply.strings[0].empty());
}

TEST_F(AgentFileOpsTest, PickFolderAnswersAProgramWhenThePageAsksForOne) {
    const auto ops = MakeOps();
    const std::filesystem::path program = outside_ / "game.exe";
    std::ofstream(program) << "x";
    picked = program.wstring();
    const AgentFrame reply =
        ops->PickFolder(Request(AgentOp::PickFolder, {ce::frontend::agent::kPickProgram}, {std::string()}));
    ExpectOk(reply);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.strings[0], Wire(std::filesystem::path(canonical_base_ + L"\\outside\\game.exe")));
    EXPECT_EQ(pick_targets, std::vector<PickTarget>{PickTarget::Program});

    const std::filesystem::path dll = outside_ / "reshade.dll";
    std::ofstream(dll) << "x";
    picked = dll.wstring();
    const AgentFrame dll_reply =
        ops->PickFolder(Request(AgentOp::PickFolder, {ce::frontend::agent::kPickDll}, {std::string()}));
    ExpectOk(dll_reply);
    ASSERT_EQ(dll_reply.strings.size(), 1u);
    EXPECT_EQ(dll_reply.strings[0], Wire(std::filesystem::path(canonical_base_ + L"\\outside\\reshade.dll")));
    EXPECT_EQ(pick_targets, (std::vector<PickTarget>{PickTarget::Program, PickTarget::Dll}));

    // Each dialog answers its own kind, whatever the shell handed back.
    picked = outside_.wstring();
    EXPECT_EQ(ops->PickFolder(Request(AgentOp::PickFolder, {ce::frontend::agent::kPickProgram}, {std::string()}))
                  .status,
              AgentStatus::Refused);
    EXPECT_EQ(ops->PickFolder(Request(AgentOp::PickFolder, {ce::frontend::agent::kPickDll}, {std::string()})).status,
              AgentStatus::Refused);
    picked = program.wstring();
    EXPECT_EQ(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {std::string()})).status, AgentStatus::Refused);
    EXPECT_EQ(ops->PickFolder(Request(AgentOp::PickFolder, {3}, {std::string()})).status, AgentStatus::Refused);
}

TEST_F(AgentFileOpsTest, PickFolderRefusesAFailureOfThePickerItself) {
    const auto ops = MakeOps();
    pick_result = false;
    ExpectRefused(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {Wire(out_)})), pick_why);
    // An empty start folder is allowed: the dialog then opens where it would have opened on its own.
    pick_result = true;
    picked.clear();
    ExpectOk(ops->PickFolder(Request(AgentOp::PickFolder, {0}, {std::string()})));
    EXPECT_EQ(pick_starts.back(), std::wstring());
}

TEST_F(AgentFileOpsTest, InstallWiresEveryOpAndLeavesTheOthersPending) {
    const auto ops = MakeOps();
    AgentService service;
    ops->Install(service);
    for (const AgentOp op : {AgentOp::OpenForRead, AgentOp::ListFolder, AgentOp::Rename, AgentOp::Recycle,
                             AgentOp::Reveal, AgentOp::OpenExternal, AgentOp::PickFolder})
        EXPECT_TRUE(service.implemented(op)) << AgentOpName(static_cast<uint16_t>(op));
    EXPECT_FALSE(service.implemented(AgentOp::Launch));
    const AgentFrame pending = service.Handle(Request(AgentOp::Launch, {0}, {Wire(out_ / "note.txt")}));
    EXPECT_EQ(pending.status, AgentStatus::NotImplementedInThisBuild);
    // The service answers through the installed body and keeps the request's id.
    const AgentFrame answered = service.Handle(Request(AgentOp::Reveal, {}, {Wire(out_ / "note.txt")}));
    EXPECT_EQ(answered.status, AgentStatus::Ok);
    EXPECT_EQ(answered.request_id, 11u);
}

}  // namespace
