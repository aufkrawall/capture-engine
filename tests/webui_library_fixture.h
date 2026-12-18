// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's route fixture: the scripted desktop-user agent and the temporary folder tree the two unit tests
// drive (tests/test_webui_library_routes.cpp for the listing, the probe and the picture read, and
// tests/test_webui_library_actions.cpp for the four mutations).
//
// Nothing here lists a real media folder or moves a real file: the agent's answers are written down, and the one row
// that reads bytes writes its own picture into the test's temporary folder.
#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_library_api.h"
#include "frontend/webui/webui_library_routes.h"
#include "tests/webui_fakes.h"

namespace ce::test_webui_library {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentLink;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::HeaderOf;
using ce::frontend::agent::MakeAgentPendingReply;
using ce::frontend::agent::MakeAgentRefusal;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::WebUiLibraryRoutes;
using ce::frontend::webui::testing::FakeRuntime;

namespace library_api = ce::frontend::webui::library_api;

// The names the runtime writes: `<prefix>_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>.<ext>`, UTC to the millisecond. The two
// stamps below are 2026-12-07T10:10:10.123Z and 2026-12-07T11:22:33.456Z, whose Unix milliseconds a page shows.
inline constexpr const char* kRecording = "capture_20261207T101010123Z_p4242_s0.mp4";
inline constexpr const char* kReplay = "Scripted_replay_20261207T101010124Z_p4242_s0.mp4";
inline constexpr const char* kScreenshot = "screenshot_20261207T112233456Z_p4242_s0.png";
inline constexpr const char* kScreenshotHdr = "screenshot_20261207T112233456Z_p4242_s0.avif";
inline constexpr int64_t kRecordingMs = 1796638210123;
inline constexpr int64_t kScreenshotMs = 1796642553456;

inline HttpRequest Request(std::string method, std::string_view path, std::string query = {}, std::string body = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path.assign(path);
    request.target = request.path;
    request.query = std::move(query);
    request.body = std::move(body);
    request.version = "HTTP/1.1";
    return request;
}

inline JsonValue ParseBody(const HttpResponse& response) {
    JsonValue value;
    const auto result = ce::frontend::webui::ParseJson(response.body, value, JsonLimits{});
    EXPECT_TRUE(result.ok()) << ce::frontend::webui::JsonParseErrorMessage(result.error) << ": " << response.body;
    return value;
}

inline std::string TextOf(const JsonValue& value, std::string_view name) {
    const JsonValue* member = value.Member(name);
    EXPECT_NE(member, nullptr) << "no member \"" << std::string(name) << "\"";
    return member ? member->text : std::string();
}

inline int64_t IntOf(const JsonValue& value, std::string_view name) {
    int64_t number = 0;
    EXPECT_TRUE(value.GetInt(name, number)) << "no number \"" << std::string(name) << "\"";
    return number;
}

inline std::string ErrorCode(const HttpResponse& response) {
    return TextOf(ParseBody(response), "error");
}

inline std::string ErrorMessage(const HttpResponse& response) {
    return TextOf(ParseBody(response), "message");
}

// One record of a folder listing, as the agent writes it (FormatListEntryRecord); `modified_ms` 0 is no write time.
inline std::string Record(std::string_view name, uint64_t size, bool file = true, int64_t modified_ms = 0) {
    ce::frontend::agent::AgentListEntry entry;
    entry.name = std::string(name);
    entry.size = size;
    entry.file = file;
    entry.modified_unix_ms = modified_ms;
    return ce::frontend::agent::FormatListEntryRecord(entry);
}

// The agent as these routes read it: one listing scripted per folder, one probe, one open whose handle this process may
// duplicate, and the four mutations. `answer` replaces the whole script for a frame no body would build.
class LibraryAgent final : public AgentLink {
public:
    AgentFrame Call(const AgentFrame& request) override {
        requests.push_back(request);
        if (answer)
            return answer(request);
        switch (request.op) {
            case AgentOp::ListFolder:
                return List(request);
            case AgentOp::ProbeMedia:
                return Probe(request);
            case AgentOp::OpenForRead:
                return Open(request);
            case AgentOp::Rename:
                return Mutation(request, rename_status, rename_sentence);
            case AgentOp::Recycle:
                return Mutation(request, recycle_status, recycle_sentence);
            case AgentOp::Reveal:
                return Mutation(request, reveal_status, reveal_sentence);
            case AgentOp::OpenExternal:
                return Mutation(request, open_external_status, open_external_sentence);
            default:
                return MakeAgentPendingReply(request);
        }
    }

    HANDLE DuplicateFileHandle(int64_t value) override {
        ++duplicates;
        if (value != handle_value || native_file.empty())
            return nullptr;
        return CreateFileW(native_file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    const AgentFrame* LastRequest(AgentOp op) const {
        for (auto it = requests.rbegin(); it != requests.rend(); ++it) {
            if (it->op == op)
                return &*it;
        }
        return nullptr;
    }

    size_t Count(AgentOp op) const {
        size_t count = 0;
        for (const AgentFrame& request : requests)
            count += request.op == op ? 1 : 0;
        return count;
    }

    std::function<AgentFrame(const AgentFrame&)> answer;
    std::vector<AgentFrame> requests;
    // Folder path -> its pages, each page a list of records.
    std::map<std::string, std::vector<std::vector<std::string>>> pages;
    // Folder path -> the canonical name the agent answers for it, when the two differ (a mapped drive letter).
    std::map<std::string, std::string> canonical_folders;
    std::set<std::string> refused_folders;  // the folders that cannot be read while the others can
    AgentStatus list_status = AgentStatus::Ok;
    std::string list_sentence = "Your media folder could not be read (Win32 5).";
    // The probe's own answer, in the op's six fields and its two strings plus one record per audio track.
    int64_t duration_ms = 61234;
    int64_t width = 2560;
    int64_t height = 1440;
    int64_t video = 1;
    int64_t audio = 1;
    std::vector<std::string> tracks = {"0|aac|2|48000|und|"};
    std::string container = "mp4";
    AgentStatus probe_status = AgentStatus::Ok;
    std::string probe_sentence = "The path is not inside one of the folders the settings name.";
    // The picture read: a file this process opened, handed over by value.
    std::wstring native_file;
    int64_t handle_value = 9;
    AgentStatus open_status = AgentStatus::Ok;
    std::string open_sentence = "The path is a folder, not a file.";
    int duplicates = 0;
    // The four mutations.
    AgentStatus rename_status = AgentStatus::Ok;
    std::string rename_sentence = "The new path is not inside one of the folders the settings name.";
    AgentStatus recycle_status = AgentStatus::Ok;
    std::string recycle_sentence = "The item was not recycled.";
    AgentStatus reveal_status = AgentStatus::Ok;
    std::string reveal_sentence = "Explorer refused to show the item (0x80004005).";
    // The `open_external` op's own answer, apart from `open_status` above: that one is the picture read.
    AgentStatus open_external_status = AgentStatus::Ok;
    std::string open_external_sentence =
        "Windows could not open the file with the program it is associated with (shell error 31).";
    int64_t recycle_size = 812345;

private:
    AgentFrame List(const AgentFrame& request) {
        if (list_status != AgentStatus::Ok)
            return MakeAgentRefusal(HeaderOf(request), list_status, list_sentence);
        const std::string folder = request.strings.empty() ? std::string() : request.strings.front();
        if (refused_folders.count(folder) != 0)
            return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, list_sentence);
        const auto found = pages.find(folder);
        const size_t page = request.fields.empty() ? 0 : static_cast<size_t>(request.fields[0]);
        if (found == pages.end()) {
            // A folder this row did not script is empty, which is what a real agent answers for one. Answering "not
            // implemented" here would make every row that does not care about a folder's contents assert against a lie.
            AgentFrame empty;
            empty.request_id = request.request_id;
            empty.op = request.op;
            empty.status = AgentStatus::Ok;
            empty.fields = {0, 0, 0};
            empty.strings.push_back(folder);
            return empty;
        }
        if (page >= found->second.size())
            return MakeAgentPendingReply(request);
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        const bool more = page + 1 < found->second.size();
        reply.fields = {more ? static_cast<int64_t>(page + 1) : 0, static_cast<int64_t>(found->second[page].size()),
                        more ? 1 : 0};
        const auto canonical = canonical_folders.find(folder);
        reply.strings.push_back(canonical == canonical_folders.end() ? folder : canonical->second);
        for (const std::string& record : found->second[page])
            reply.strings.push_back(record);
        return reply;
    }

    AgentFrame Probe(const AgentFrame& request) {
        if (probe_status != AgentStatus::Ok)
            return MakeAgentRefusal(HeaderOf(request), probe_status, probe_sentence);
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {duration_ms, width, height, video, audio, static_cast<int64_t>(tracks.size())};
        reply.strings = {request.strings.empty() ? std::string() : request.strings.front(), container};
        for (const std::string& track : tracks)
            reply.strings.push_back(track);
        return reply;
    }

    AgentFrame Open(const AgentFrame& request) {
        if (open_status != AgentStatus::Ok)
            return MakeAgentRefusal(HeaderOf(request), open_status, open_sentence);
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {handle_value, 0};
        reply.strings = {request.strings.empty() ? std::string() : request.strings.front(), "image/png"};
        return reply;
    }

    // What a real body answers for each of the four: a rename names the path it moved to, a recycle the bytes the item
    // occupied, and a reveal and an open the path the shell was handed.
    AgentFrame Mutation(const AgentFrame& request, AgentStatus status, const std::string& sentence) const {
        if (status != AgentStatus::Ok)
            return MakeAgentRefusal(HeaderOf(request), status, sentence);
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        if (request.op == AgentOp::Rename) {
            reply.strings.assign(1, request.strings.size() > 1 ? request.strings[1] : std::string());
        } else if (request.op == AgentOp::Recycle) {
            reply.fields.assign(1, recycle_size);
            reply.strings.assign(1, request.strings.empty() ? std::string() : request.strings.front());
        } else {
            reply.strings.assign(1, request.strings.empty() ? std::string() : request.strings.front());
        }
        return reply;
    }
};

// A temporary folder per test, with the three folders the settings name, so nothing is written into the tree and two
// rows cannot read each other's file.
class LibraryFixture : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        base_ = std::filesystem::temp_directory_path() /
                ("webui_library_routes." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_));
        for (const char* folder : {"Videos", "Replays", "Pictures"})
            ASSERT_TRUE(std::filesystem::create_directories(base_ / folder));
        runtime.paths_known = true;
        runtime.settings_paths.output_dir = Utf8(base_ / "Videos");
        runtime.settings_paths.replay_dir = Utf8(base_ / "Replays");
        runtime.settings_paths.screenshot_dir = Utf8(base_ / "Pictures");
        runtime.agent = &agent;
        routes = std::make_unique<WebUiLibraryRoutes>(runtime);
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    static std::string Utf8(const std::filesystem::path& path) {
        std::string text;
        EXPECT_TRUE(ce::frontend::agent::WideToUtf8(path.wstring(), text));
        return text;
    }

    std::string Folder(const char* name) const {
        return Utf8(base_ / name);
    }

    // One folder's scripted pages, keyed by the folder the settings name.
    void Script(const char* folder, std::vector<std::vector<std::string>> pages) {
        agent.pages[Folder(folder)] = std::move(pages);
    }

    void WriteFileBytes(const std::string& name, std::string_view bytes) {
        const std::filesystem::path path = base_ / "Pictures" / name;
        const HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(file, INVALID_HANDLE_VALUE);
        DWORD written = 0;
        ASSERT_TRUE(WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != FALSE);
        CloseHandle(file);
        ASSERT_EQ(static_cast<size_t>(written), bytes.size());
    }

    // A file whose length is set without storing the bytes: the only way to hand the picture bound a file too large to
    // write, so the bound is tested rather than the disk.
    std::wstring MakeSparseFile(const std::string& name, uint64_t size) {
        const std::filesystem::path path = base_ / "Pictures" / name;
        const HANDLE file =
            CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        EXPECT_NE(file, INVALID_HANDLE_VALUE);
        LARGE_INTEGER end = {};
        end.QuadPart = static_cast<LONGLONG>(size);
        EXPECT_TRUE(SetFilePointerEx(file, end, nullptr, FILE_BEGIN) != FALSE);
        EXPECT_TRUE(SetEndOfFile(file) != FALSE);
        CloseHandle(file);
        return path.wstring();
    }

    HttpResponse Exchange(const HttpRequest& request) {
        HttpResponse response;
        EXPECT_TRUE(routes->Handle(request, request.path, response));
        return response;
    }

    HttpResponse Get(std::string_view path, std::string query = {}) {
        return Exchange(Request("GET", path, std::move(query)));
    }

    HttpResponse Post(std::string_view path, std::string body) {
        return Exchange(Request("POST", path, {}, std::move(body)));
    }

    std::filesystem::path base_;
    FakeRuntime runtime;
    LibraryAgent agent;
    std::unique_ptr<WebUiLibraryRoutes> routes;
};

}  // namespace ce::test_webui_library
