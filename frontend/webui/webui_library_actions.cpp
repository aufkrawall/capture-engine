// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's four mutations of webui_library_api.h (see webui_library_routes.h for what the module owns):
// rename, recycle, reveal and open. The listing, the probe and the picture read live in webui_library_routes.cpp.
//
// None of the four touches a file itself. Each one validates a name (webui_library_internal.h), joins it to the folder
// the settings name, and asks the desktop-user agent to do the work as the person at the desk - so an elevated tray
// moves, recycles, shows and opens files it could not touch with its own token (invariant 3), and a request that
// arrives with a path instead of a folder and a name is refused before any folder is joined.
//
// `reveal` and `open` stay two answers because they are two things: an Explorer window with the file selected, and the
// file handed to the program the desk user's machine associates with it. Neither is the other's fallback.
#include "frontend/webui/webui_library_api.h"
#include "frontend/webui/webui_library_routes.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_library_internal.h"
#include "frontend/webui/webui_router.h"

namespace ce::frontend::webui {
namespace {

using namespace library_api;
using namespace library_detail;

// What one mutation names: one of the three folders the settings resolve, the file in it, and - for a rename - the name
// that file becomes. `path` and `target` are the two joined forms the agent is asked about; nothing else of the request
// reaches it.
struct ItemRequest {
    FolderKind kind = FolderKind::Recordings;
    std::string name;
    std::string path;
    std::string target;
};

bool ReadBody(const HttpRequest& request, JsonValue& body, HttpResponse& out) {
    if (request.body.size() > kMaxBodyBytes) {
        WebUiRouter::WriteError(out, 413, "body_too_large", "That request is larger than this address accepts.");
        return false;
    }
    JsonLimits limits;
    limits.max_bytes = kMaxBodyBytes;
    limits.max_depth = 3;
    limits.max_values = 8;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object) {
        WebUiRouter::WriteError(out, 400, kInvalidBodyCode,
                                "Send {\"folder\":\"recordings|replays|screenshots\",\"name\":\"<file>\"}.");
        return false;
    }
    return true;
}

// One mutation's request, or a written refusal. The three rules that matter are all here: the folder is a word this
// build knows, the name is one a folder can hold, and a rename keeps the extension the file already has.
bool ReadItemRequest(RuntimeFacade& runtime, const HttpRequest& request, bool with_target, ItemRequest& out,
                     HttpResponse& response) {
    JsonValue body;
    if (!ReadBody(request, body, response))
        return false;
    std::string folder;
    if (!body.GetString(kFolderMember, folder) || !FolderKindFromWord(folder, out.kind)) {
        WebUiRouter::WriteError(response, 400, kInvalidNameCode,
                                "Say which folder the file is in: recordings, replays or screenshots.");
        return false;
    }
    std::string name;
    if (!body.GetString(kNameMember, name) || name.empty()) {
        WebUiRouter::WriteError(response, 400, kInvalidNameCode, "Name the file inside that folder.");
        return false;
    }
    if (!IsPlainMediaName(name)) {
        WebUiRouter::WriteError(response, 400, kInvalidNameCode,
                                "A file is named by its own name: no folder in it, no trailing dot or space, and one "
                                "of the extensions this "
                                "page lists.");
        return false;
    }
    out.name = std::move(name);
    if (with_target) {
        std::string target;
        if (!body.GetString(kToMember, target) || target.empty()) {
            WebUiRouter::WriteError(response, 400, kInvalidNameCode, "Enter the name the file becomes.");
            return false;
        }
        if (!IsPlainMediaName(target)) {
            WebUiRouter::WriteError(response, 400, kInvalidNameCode,
                                    "The new name is one this page lists: no folder in it, no trailing dot or space, "
                                    "and a media extension.");
            return false;
        }
        // A rename changes the name and nothing else, so the extension stays: the bytes are the same file, and a
        // picture that became `.mp4` would be a page lying about its own content.
        if (LowerExtension(target) != LowerExtension(out.name)) {
            WebUiRouter::WriteError(response, 400, kInvalidNameCode,
                                    "Keep the extension the file has: a rename does not change what the file is.");
            return false;
        }
        out.target = std::move(target);
    }
    SettingsPaths paths;
    if (!runtime.ResolveSettingsPaths(paths)) {
        WebUiRouter::WriteError(response, 503, kLibraryUnavailableCode, FolderMissingSentence(out.kind));
        return false;
    }
    const std::string* folder_path = FolderOf(paths, out.kind);
    if (folder_path == nullptr) {
        WebUiRouter::WriteError(response, 503, kLibraryUnavailableCode, FolderMissingSentence(out.kind));
        return false;
    }
    out.path = JoinFolder(*folder_path, out.name);
    if (with_target)
        out.target = JoinFolder(*folder_path, out.target);
    return true;
}

// The answer for a reply whose shape this build cannot read: two builds disagreeing rather than something a person can
// fix from the page.
void WriteUnreadable(HttpResponse& out) {
    WebUiRouter::WriteError(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
}

void WriteJson(HttpResponse& out, const JsonWriter& writer) {
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.complete()
                   ? writer.str()
                   : std::string("{\"error\":\"internal\",\"message\":\"The server could not build the answer.\"}");
    out.status = 200;
}

void WriteName(HttpResponse& out, std::string_view name) {
    JsonWriter writer(160);
    writer.BeginObject();
    writer.Key("name");
    writer.String(name);
    writer.EndObject();
    WriteJson(out, writer);
}

}  // namespace

void WebUiLibraryRoutes::HandleRename(const HttpRequest& request, HttpResponse& out) {
    ItemRequest item;
    if (!ReadItemRequest(runtime_, request, /*with_target=*/true, item, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WebUiRouter::WriteError(out, 503, kNoAgentCode,
                                "The desktop-user agent is not running, so nothing could be renamed.");
        return;
    }
    agent::AgentFrame rename = agent::MakeAgentRequest(agent::AgentOp::Rename, NextRequestId());
    rename.strings = {item.path, item.target};
    const agent::AgentFrame reply = link->Call(rename);
    if (!Answered(reply, 409, kRenameRefusedCode, "The file could not be renamed.", out))
        return;
    if (!reply.fields.empty() || reply.strings.size() != 1) {
        WriteUnreadable(out);
        return;
    }
    // The agent answers the path it moved the file to, in the kernel's own spelling; the page is told its leaf and
    // never the folder, which is the one thing a page has no business carrying.
    const std::string name = LeafOf(reply.strings.front());
    if (name.empty()) {
        WriteUnreadable(out);
        return;
    }
    WriteName(out, name);
}

void WebUiLibraryRoutes::HandleRecycle(const HttpRequest& request, HttpResponse& out) {
    ItemRequest item;
    if (!ReadItemRequest(runtime_, request, /*with_target=*/false, item, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WebUiRouter::WriteError(out, 503, kNoAgentCode,
                                "The desktop-user agent is not running, so nothing could be moved to the Recycle Bin.");
        return;
    }
    agent::AgentFrame recycle = agent::MakeAgentRequest(agent::AgentOp::Recycle, NextRequestId());
    recycle.strings.push_back(item.path);
    const agent::AgentFrame reply = link->Call(recycle);
    if (!Answered(reply, 409, kRecycleRefusedCode, "The file could not be moved to the Recycle Bin.", out))
        return;
    if (reply.fields.size() != 1 || reply.fields[0] < 0 || reply.strings.size() != 1) {
        WriteUnreadable(out);
        return;
    }
    JsonWriter writer(96);
    writer.BeginObject();
    writer.Key("size");
    writer.Unsigned(static_cast<uint64_t>(reply.fields[0]));
    writer.EndObject();
    WriteJson(out, writer);
}

void WebUiLibraryRoutes::HandleOpen(const HttpRequest& request, HttpResponse& out) {
    ItemRequest item;
    if (!ReadItemRequest(runtime_, request, /*with_target=*/false, item, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WebUiRouter::WriteError(out, 503, kNoAgentCode,
                                "The desktop-user agent is not running, so nothing could be opened.");
        return;
    }
    agent::AgentFrame open = agent::MakeAgentRequest(agent::AgentOp::OpenExternal, NextRequestId());
    open.strings.push_back(item.path);
    const agent::AgentFrame reply = link->Call(open);
    if (!Answered(reply, 409, kOpenRefusedCode, "The file could not be opened in the program Windows uses for it.",
                  out))
        return;
    // The op's reply is the canonical path the shell was handed; the page is told the name it asked about, because that
    // is the one fact it can already show.
    if (!reply.fields.empty() || reply.strings.size() != 1) {
        WriteUnreadable(out);
        return;
    }
    WriteName(out, item.name);
}

void WebUiLibraryRoutes::HandleReveal(const HttpRequest& request, HttpResponse& out) {
    ItemRequest item;
    if (!ReadItemRequest(runtime_, request, /*with_target=*/false, item, out))
        return;
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WebUiRouter::WriteError(out, 503, kNoAgentCode,
                                "The desktop-user agent is not running, so Explorer could not be asked to show it.");
        return;
    }
    agent::AgentFrame reveal = agent::MakeAgentRequest(agent::AgentOp::Reveal, NextRequestId());
    reveal.strings.push_back(item.path);
    const agent::AgentFrame reply = link->Call(reveal);
    if (!Answered(reply, 409, kRevealRefusedCode, "Explorer could not be asked to show that file.", out))
        return;
    // The op's reply is the path Explorer selected; the page is told the name it asked about, because the selection is
    // the one fact it can already show.
    if (!reply.fields.empty() || reply.strings.size() != 1) {
        WriteUnreadable(out);
        return;
    }
    WriteName(out, item.name);
}

}  // namespace ce::frontend::webui
