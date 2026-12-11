// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Benchmarks page's two serve paths of webui_benchmarks_api.h (see webui_benchmarks_routes.h for what they own):
// the report files the settings' benchmarks folder holds, and one report's bytes.
#include "frontend/webui/webui_benchmarks_api.h"
#include "frontend/webui/webui_benchmarks_routes.h"

#include <windows.h>

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

using namespace benchmarks_api;

constexpr std::string_view kListRoute = kListPath.substr(1);
constexpr std::string_view kReportRoute = kReportPath.substr(1);
constexpr std::string_view kOpenRoute = kOpenPath.substr(1);

const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

void WriteJson(HttpResponse& out, const JsonWriter& writer) {
    // The caller owns `status`: an error document keeps the status it was written for.
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.complete()
                   ? writer.str()
                   : std::string("{\"error\":\"internal\",\"message\":\"The server could not build the answer.\"}");
}

// One sentence per answer, none of them carrying a path or a report's name: this route logs nothing, and a screenshot
// of the page must not become a folder name.
void WriteFailure(HttpResponse& out, int status, std::string_view code, std::string_view sentence) {
    WebUiRouter::WriteError(out, status, code, sentence);
}

// The answer for "the agent is not running", in the seam's own words: a session whose agent refused to start says why.
void WriteNoAgent(HttpResponse& out, const std::string& sentence) {
    WriteFailure(out, 503, kNoAgentCode, sentence.empty() ? "The desktop-user agent is not running." : sentence);
}

// What one address answers when the agent refuses or fails: the two outcomes whose status and words differ between the
// listing and the report read, while "not running" and "not in this build" are the same sentence on both.
struct FailureAnswers {
    int refused_status = 0;
    std::string_view refused_code;
    std::string_view refused_sentence;  // used when the agent's own refusal carried no sentence
    int failed_status = 0;
    std::string_view failed_code;
    std::string_view failed_sentence;
    // A listing's folder is the settings' own, so the rule its refusal names is what a page may show. A report's name is
    // the person's file, and what a refusal says about it stays in the agent's log: the read sets this false.
    bool keep_agent_refusal_sentence = true;
};

// True when the agent answered Ok, so the caller reads the reply; otherwise the answer is written and it returns false.
bool Answered(const agent::AgentFrame& reply, const FailureAnswers& answers, HttpResponse& out) {
    switch (reply.status) {
        case agent::AgentStatus::Ok:
            return true;
        case agent::AgentStatus::Unavailable:
            WriteNoAgent(out, reply.strings.empty() ? std::string() : reply.strings.front());
            return false;
        case agent::AgentStatus::NotImplementedInThisBuild:
            WriteFailure(
                out, 501, kNotImplementedCode,
                reply.strings.empty() ? "This build cannot read your benchmark reports." : reply.strings.front());
            return false;
        case agent::AgentStatus::Refused:
            // The agent's own sentence where it wrote one: its refusals name the rule ("not inside one of the folders
            // the settings name") and never the path, which is the one fact this route could not answer with anyway.
            WriteFailure(out, answers.refused_status, answers.refused_code,
                         answers.keep_agent_refusal_sentence && !reply.strings.empty() ? reply.strings.front()
                                                                                      : answers.refused_sentence);
            return false;
        case agent::AgentStatus::Internal:
            WriteFailure(out, answers.failed_status, answers.failed_code, answers.failed_sentence);
            return false;
    }
    return false;
}

// The owner of a handle whose lifetime this file owns: the file the agent leased for one report read.
struct HandleCloser {
    void operator()(void* handle) const {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
            CloseHandle(static_cast<HANDLE>(handle));
    }
};
using FileHandle = std::unique_ptr<void, HandleCloser>;

FileHandle Adopt(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
        return FileHandle();
    return FileHandle(handle);
}

// The file's length, which is the one number this route's bound and its body both come from; nothing on the wire is
// trusted for it.
bool SizeOf(HANDLE file, uint64_t& out) {
    LARGE_INTEGER size = {};
    if (GetFileSizeEx(file, &size) == FALSE || size.QuadPart < 0)
        return false;
    out = static_cast<uint64_t>(size.QuadPart);
    return true;
}

// Reads the whole file from its first byte. A short read is the file shrinking under the answer, and the caller decides
// that rather than sending bytes whose count the answer does not promise.
bool ReadAll(HANDLE file, uint64_t size, std::string& out) {
    LARGE_INTEGER position = {};
    position.QuadPart = 0;
    if (SetFilePointerEx(file, position, nullptr, FILE_BEGIN) == FALSE)
        return false;
    out.assign(static_cast<size_t>(size), '\0');
    size_t done = 0;
    while (done < out.size()) {
        DWORD read = 0;
        const DWORD want = static_cast<DWORD>(out.size() - done);
        if (ReadFile(file, out.data() + done, want, &read, nullptr) == FALSE)
            return false;
        if (read == 0)
            break;
        done += read;
    }
    return done == out.size();
}

// A case-insensitive ordinal suffix test over the ASCII letters: a report's extension is data a person typed.
bool HasReportSuffix(std::string_view name) {
    if (name.size() <= kReportSuffix.size())
        return false;
    const std::string_view tail = name.substr(name.size() - kReportSuffix.size());
    for (size_t index = 0; index < tail.size(); ++index) {
        char character = tail[index];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        if (character != kReportSuffix[index])
            return false;
    }
    return true;
}

// The name rules the report address answers itself: a separator would name another folder, "." and ".." are refused on
// the text like the agent refuses them, a trailing dot or space is one Windows rewrites before it resolves it, and a
// name that is only the extension names no report.
bool IsPlainReportName(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameBytes)
        return false;
    if (name == "." || name == "..")
        return false;
    if (name.find('\\') != std::string_view::npos || name.find('/') != std::string_view::npos)
        return false;
    if (name.back() == '.' || name.back() == ' ')
        return false;
    if (name.size() == kReportSuffix.size())
        return false;
    return HasReportSuffix(name);
}

// The folder's own name, for the page's sentence: a listing answer never carries a path.
std::string LeafOf(std::string_view folder) {
    const size_t cut = folder.find_last_of("\\/");
    const std::string_view leaf = cut == std::string_view::npos ? folder : folder.substr(cut + 1);
    return std::string(leaf);
}

// The report's path, built from the settings' folder and a name that already passed the rules above: UTF-8 text, not a
// filesystem path, so the agent decodes exactly the bytes the settings hold.
std::string JoinFolder(std::string_view folder, std::string_view name) {
    std::string path(folder);
    if (!path.empty() && path.back() != '\\' && path.back() != '/')
        path.push_back('\\');
    path.append(name);
    return path;
}

// One page of the listing, as far as this route reads it: the next cursor, whether more follow, and the entries.
struct ListPage {
    int64_t next = 0;
    bool more = false;
    std::vector<agent::AgentListEntry> entries;
};

bool ReadListAnswer(const agent::AgentFrame& reply, ListPage& out) {
    if (reply.fields.size() != 3 || reply.strings.empty())
        return false;
    const int64_t next = reply.fields[0];
    const int64_t count = reply.fields[1];
    const int64_t more = reply.fields[2];
    if (next < 0 || count < 0 || count > kFolderPageEntries || (more != 0 && more != 1))
        return false;
    // One string per entry, plus the folder they came from: a frame that promises more records than it carries would
    // make this route read past its own bound.
    if (reply.strings.size() != static_cast<size_t>(count) + 1)
        return false;
    out.next = next;
    out.more = more == 1;
    out.entries.clear();
    for (size_t index = 1; index < reply.strings.size(); ++index) {
        agent::AgentListEntry entry;
        if (!agent::ReadListEntryRecord(reply.strings[index], entry))
            return false;
        out.entries.push_back(std::move(entry));
    }
    return true;
}

// The agent's open_for_read answer, as far as this route reads it: the handle value. The content type is the agent's
// guess at a container, and this address answers text whatever it says.
struct OpenAnswer {
    int64_t handle = 0;
};

bool ReadOpenAnswer(const agent::AgentFrame& reply, OpenAnswer& out) {
    if (reply.fields.size() != 2 || reply.strings.size() != 2)
        return false;
    if (reply.fields[0] <= 0)
        return false;
    out.handle = reply.fields[0];
    return true;
}

}  // namespace

WebUiBenchmarksRoutes::WebUiBenchmarksRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

bool WebUiBenchmarksRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path == kOpenRoute) {
        if (request.method == "POST")
            HandleOpen(request, out);
        else
            WriteFailure(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    const bool listing = path == kListRoute;
    if (!listing && path != kReportRoute)
        return false;
    // The two reads answer GET only. HEAD is served like GET and the serializer drops the body, so a page can ask what
    // a report would cost without reading it.
    if (request.method != "GET" && request.method != "HEAD") {
        WriteFailure(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    if (listing)
        HandleList(out);
    else
        HandleReport(request, out);
    return true;
}

void WebUiBenchmarksRoutes::HandleList(HttpResponse& out) {
    // The folder is the settings', never a query's: this address lists one folder and cannot be pointed at another.
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.benchmark_dir.empty()) {
        JsonWriter writer(256);
        writer.BeginObject();
        writer.Key("available");
        writer.Bool(false);
        writer.Key("message");
        writer.String("Capture Engine does not know where your benchmark reports are.");
        writer.EndObject();
        WriteJson(out, writer);
        out.status = 200;
        return;
    }
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    // What this address answers when the folder itself cannot be read: the agent's refusal sentence is about the folder
    // the settings name, so it is repeated as it is.
    const FailureAnswers answers = {
        409, kBenchmarksUnavailableCode, "Your benchmarks folder could not be read.",
        502, kBenchmarksUnreadableCode,  "The desktop-user agent could not read your benchmarks."};

    std::vector<agent::AgentListEntry> reports;
    bool truncated = false;
    bool more = false;
    bool missing = false;
    int64_t cursor = 0;
    std::string folder;
    for (int page = 0; page < kMaxFolderPages; ++page) {
        agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::ListFolder, NextRequestId());
        request.fields.push_back(cursor);
        request.fields.push_back(kFolderPageEntries);
        request.strings.push_back(paths.benchmark_dir);
        const agent::AgentFrame reply = link->Call(request);
        // A folder that does not exist yet holds no report: the runtime creates it when it writes the first one, so
        // this is an empty list in its own words and not the Win32 sentence of a failed open.
        if (page == 0 && reply.status == agent::AgentStatus::Refused &&
            agent::AgentRefusalCodeOf(reply) == agent::AgentRefusalCode::NotFound) {
            missing = true;
            break;
        }
        if (!Answered(reply, answers, out))
            return;
        ListPage answer;
        if (!ReadListAnswer(reply, answer)) {
            WriteFailure(out, 502, kBenchmarksUnreadableCode, "The agent answered a frame this build cannot read.");
            return;
        }
        if (page == 0)
            folder = reply.strings.front();
        more = answer.more;
        for (agent::AgentListEntry& entry : answer.entries) {
            if (!entry.file || !HasReportSuffix(entry.name) || entry.name.size() > kMaxNameBytes)
                continue;
            if (reports.size() == kMaxListedReports) {
                truncated = true;
                break;
            }
            reports.push_back(std::move(entry));
        }
        if (truncated || !more)
            break;
        if (answer.next <= cursor) {
            // A cursor that does not move would make this route ask the same page forever: the listing is what it has.
            truncated = true;
            break;
        }
        cursor = answer.next;
    }
    // The budget ended with pages left, or the folder holds more reports than one document carries.
    truncated = truncated || more;

    JsonWriter writer(1024 + reports.size() * 96);
    writer.BeginObject();
    writer.Key("available");
    writer.Bool(true);
    writer.Key("folder");
    writer.String(LeafOf(folder.empty() ? std::string_view(paths.benchmark_dir) : std::string_view(folder)));
    writer.Key("truncated");
    writer.Bool(truncated);
    if (missing) {
        writer.Key("missing");
        writer.Bool(true);
    }
    writer.Key("reports");
    writer.BeginArray();
    for (const agent::AgentListEntry& report : reports) {
        writer.BeginObject();
        writer.Key("name");
        writer.String(report.name);
        writer.Key("size");
        writer.Unsigned(report.size);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteJson(out, writer);
    out.status = 200;
}

bool WebUiBenchmarksRoutes::ReadReportName(const HttpRequest& request, std::string& report, std::string& path,
                                           HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* name = FindParameter(pairs, kNameParameter);
    if (name == nullptr || name->empty() || name->size() > kMaxNameBytes) {
        WriteFailure(out, 400, kInvalidPathCode, "The request did not name a report this address can read.");
        return false;
    }
    if (!IsPlainReportName(*name)) {
        // A separator, a "." or ".." or an ending Windows rewrites is a name this address will not join to a folder;
        // anything else is a file that is not a report.
        const bool plain = name->find('\\') == std::string::npos && name->find('/') == std::string::npos;
        if (!plain || *name == "." || *name == ".." || name->back() == '.' || name->back() == ' ')
            WriteFailure(out, 400, kInvalidPathCode, "A report is named by its file name, without a folder in it.");
        else
            WriteFailure(out, 415, kUnsupportedTypeCode,
                         "This address serves the .html files of your benchmarks folder.");
        return false;
    }
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths) || paths.benchmark_dir.empty()) {
        WriteFailure(out, 503, kBenchmarksUnavailableCode,
                     "Capture Engine does not know where your benchmark reports are.");
        return false;
    }
    report = *name;
    path = JoinFolder(paths.benchmark_dir, *name);
    return true;
}

void WebUiBenchmarksRoutes::HandleOpen(const HttpRequest& request, HttpResponse& out) {
    std::string name;
    std::string path;
    if (!ReadReportName(request, name, path, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame open = agent::MakeAgentRequest(agent::AgentOp::OpenExternal, NextRequestId());
    open.strings.push_back(path);
    const FailureAnswers answers = {
        409, "open_refused",        "That report could not be opened in your browser.",
        502, kReportReadFailedCode, "The desktop-user agent could not open that report.", true};
    if (!Answered(link->Call(open), answers, out))
        return;
    JsonWriter writer(160);
    writer.BeginObject();
    writer.Key("name");
    writer.String(name);
    writer.EndObject();
    WriteJson(out, writer);
    out.status = 200;
}

void WebUiBenchmarksRoutes::HandleReport(const HttpRequest& request, HttpResponse& out) {
    std::string name;
    std::string path;
    if (!ReadReportName(request, name, path, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame open_request = agent::MakeAgentRequest(agent::AgentOp::OpenForRead, NextRequestId());
    open_request.fields.push_back(0);
    open_request.strings.push_back(path);
    const agent::AgentFrame open_reply = link->Call(open_request);
    // The route's own sentence for a refusal: a report's name is a desktop file name, and a refusal's facts about it
    // stay in the agent's own log.
    const FailureAnswers answers = {
        404, kReportUnavailableCode, "That report could not be opened (access denied or unavailable).",
        502, kReportReadFailedCode,  "The desktop-user agent could not open that report.", false};
    if (!Answered(open_reply, answers, out))
        return;
    OpenAnswer opened;
    if (!ReadOpenAnswer(open_reply, opened)) {
        WriteFailure(out, 502, kReportReadFailedCode, "The agent answered a frame this build cannot read.");
        return;
    }
    FileHandle file = Adopt(link->DuplicateFileHandle(opened.handle));
    if (!file) {
        WriteFailure(out, 502, kReportReadFailedCode, "The server could not take the agent's file over.");
        return;
    }
    uint64_t size = 0;
    if (!SizeOf(file.get(), size)) {
        WriteFailure(out, 500, kReportReadFailedCode, "That report's length could not be read.");
        return;
    }
    if (size == 0) {
        WriteFailure(out, 500, kReportReadFailedCode, "That report file is empty.");
        return;
    }
    if (size > kMaxReportBytes) {
        WriteFailure(out, 413, kReportTooLargeCode,
                     "That report is " + std::to_string(size) + " bytes, and this page reads up to " +
                         std::to_string(kMaxReportBytes) + ".");
        return;
    }
    std::string body;
    if (!ReadAll(file.get(), size, body)) {
        // The file shrank, or the kernel refused past the first byte: an answer whose Content-Length promises bytes
        // this body does not carry is worse than a sentence.
        WriteFailure(out, 500, kReportReadFailedCode, "The report changed while it was being read.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", kReportContentType);
    out.body = std::move(body);
}

}  // namespace ce::frontend::webui
