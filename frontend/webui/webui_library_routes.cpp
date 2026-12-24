// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's listing, probe and picture read of webui_library_api.h (see webui_library_routes.h for what the
// module owns): the media the settings' three folders hold, one file's probed facts, and one picture's bytes.
#include "frontend/webui/webui_library_api.h"
#include "frontend/webui/webui_library_routes.h"

#include <windows.h>

#include <cstddef>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_library_internal.h"
#include "frontend/webui/webui_router.h"

namespace ce::frontend::webui {
namespace {

using namespace library_api;
using namespace library_detail;

// The seven paths as the router hands them over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kListRoute = kListPath.substr(1);
constexpr std::string_view kInfoRoute = kInfoPath.substr(1);
constexpr std::string_view kImageRoute = kImagePath.substr(1);
constexpr std::string_view kRenameRoute = kRenamePath.substr(1);
constexpr std::string_view kRecycleRoute = kRecyclePath.substr(1);
constexpr std::string_view kRevealRoute = kRevealPath.substr(1);
constexpr std::string_view kOpenRoute = kOpenPath.substr(1);

void WriteJson(HttpResponse& out, const JsonWriter& writer) {
    // The caller owns `status`: an error document keeps the status it was written for.
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.complete()
                   ? writer.str()
                   : std::string("{\"error\":\"internal\",\"message\":\"The server could not build the answer.\"}");
}

void WriteFailure(HttpResponse& out, int status, std::string_view code, std::string_view sentence) {
    WebUiRouter::WriteError(out, status, code, sentence);
}

// The answer for "the agent is not running", in the seam's own words: a session whose agent refused to start says why.
void WriteNoAgent(HttpResponse& out, const std::string& sentence) {
    WriteFailure(out, 503, kNoAgentCode, sentence.empty() ? "The desktop-user agent is not running." : sentence);
}

// The audio tracks of one probed file, read through the protocol's own record reader (agent_protocol.h): the probe writes
// a record with FormatAudioTrackRecord and this route reads exactly what that wrote, so a track the op can answer is a
// track the page can offer - a second reader here would drift from the writer the first time either changed, and a file
// whose records did not read would be a capture the page could not open at all.
using AudioTrack = agent::AgentAudioTrack;

// One folder of one listing, and the kinds it holds. The three settings folders are commonly two or one: the replay
// folder defaults to the output folder, and a person may point all three at one place. A folder therefore carries a set
// of kinds rather than one, and the record's own extension and name decide what it is.
struct FolderPlan {
    std::string folder;
    bool recordings = false;
    bool replays = false;
    bool screenshots = false;
};

// Two spellings of one folder: the comparison folds ASCII case and ignores trailing separators, which is the rule a
// person's settings can differ by and still mean one folder.
bool SameFolder(std::string_view left, std::string_view right) {
    size_t left_size = left.size();
    while (left_size > 0 && (left[left_size - 1] == '\\' || left[left_size - 1] == '/'))
        --left_size;
    size_t right_size = right.size();
    while (right_size > 0 && (right[right_size - 1] == '\\' || right[right_size - 1] == '/'))
        --right_size;
    if (left_size != right_size)
        return false;
    for (size_t index = 0; index < left_size; ++index) {
        char one = left[index];
        char other = right[index];
        if (one >= 'A' && one <= 'Z')
            one = static_cast<char>(one - 'A' + 'a');
        if (other >= 'A' && other <= 'Z')
            other = static_cast<char>(other - 'A' + 'a');
        if (one != other)
            return false;
    }
    return true;
}

void AddFolderPlan(std::vector<FolderPlan>& plans, const std::string& folder, bool recordings, bool replays,
                   bool screenshots) {
    if (folder.empty())
        return;
    for (FolderPlan& plan : plans) {
        if (!SameFolder(plan.folder, folder))
            continue;
        plan.recordings = plan.recordings || recordings;
        plan.replays = plan.replays || replays;
        plan.screenshots = plan.screenshots || screenshots;
        return;
    }
    FolderPlan plan;
    plan.folder = folder;
    plan.recordings = recordings;
    plan.replays = replays;
    plan.screenshots = screenshots;
    plans.push_back(std::move(plan));
}

// One record of the answer: the file and the folder it lives in, as the wire words them.
struct Item {
    FolderKind kind = FolderKind::Recordings;
    std::string folder;  // the folder's own name, for the page's sentence
    std::string name;
    std::string path;
    uint64_t size = 0;
    bool has_capture = false;
    int64_t captured = 0;
    int64_t modified = 0;  // the file's last write time, 0 when the listing named none
    bool hdr = false;  // the HDR AVIF of a capture, which is never the tile's own picture when a PNG is there
    std::string stem;  // the name without its extension: one capture publishes its two variants under one seed
    bool has_pair = false;
    bool network = false;  // the folder lies on a network drive
    std::string pair_name;
    std::string pair_path;
    uint64_t pair_size = 0;
    bool consumed = false;  // the HDR variant of a pair an SDR PNG already carries
    bool in_progress = false;  // a staging file the runtime may still be writing (IsCaptureBeingWritten)
};

// One page of the agent's folder listing, read and validated: the entries, whether the folder is on the network, and
// where the next page starts.
bool AskPage(agent::AgentLink& link, uint32_t request_id, const std::string& folder, int64_t cursor,
             std::vector<agent::AgentListEntry>& entries, bool& network, bool& more, int64_t& next, bool& refused,
             HttpResponse& out) {
    agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::ListFolder, request_id);
    request.fields.push_back(cursor);
    request.fields.push_back(kFolderPageEntries);
    request.strings.push_back(folder);
    const agent::AgentFrame reply = link.Call(request);
    refused = reply.status == agent::AgentStatus::Refused;
    // A folder the settings name but the agent refuses is the page's sentence to show: the agent's refusal names the
    // rule (usually a folder the settings changed after the session started, since the roots travel on its launch
    // line).
    if (!Answered(reply, 409, kFolderRefusedCode, "Your media folder could not be read.", out))
        return false;
    if (reply.fields.size() != 3 || reply.strings.empty()) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return false;
    }
    const int64_t page_next = reply.fields[0];
    const int64_t count = reply.fields[1];
    const int64_t more_flag = reply.fields[2];
    if (page_next < 0 || count < 0 || count > kFolderPageEntries || (more_flag != 0 && more_flag != 1)) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return false;
    }
    // One string per entry, plus the folder they came from: a frame that promises more records than it carries would
    // make this route read past its own bound.
    if (reply.strings.size() != static_cast<size_t>(count) + 1) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return false;
    }
    // The agent answers the folder's canonical name, in which a mapped drive letter is already its share.
    network = reply.strings[0].rfind("\\\\", 0) == 0;
    entries.clear();
    for (size_t index = 1; index < reply.strings.size(); ++index) {
        agent::AgentListEntry entry;
        if (!agent::ReadListEntryRecord(reply.strings[index], entry)) {
            WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
            return false;
        }
        entries.push_back(std::move(entry));
    }
    more = more_flag == 1;
    next = page_next;
    return true;
}

// The moment an item stands for, which is also how the page dates it: its capture time, else its last write.
int64_t MomentOf(const Item& item) { return item.has_capture ? item.captured : item.modified; }

// One capture's two variants, joined: `screenshot_encoding.cpp` publishes the HDR AVIF and the SDR PNG under one shared
// name seed, so the pair differs only by its extension. The SDR PNG carries the pair, because it is the one every
// machine can picture; a capture that published only the AVIF is its own record and keeps `has_pair` false.
void PairHdrVariants(std::vector<Item>& pictures) {
    std::unordered_map<std::string_view, Item*> variants;  // the HDR files nobody claimed yet, by their stem
    for (Item& picture : pictures) {
        if (picture.hdr)
            variants.emplace(picture.stem, &picture);
    }
    for (Item& picture : pictures) {
        if (picture.hdr)
            continue;
        const auto found = variants.find(picture.stem);
        if (found == variants.end())
            continue;
        Item& variant = *found->second;
        picture.has_pair = true;
        picture.pair_name = variant.name;
        picture.pair_path = variant.path;
        picture.pair_size = variant.size;
        variant.consumed = true;
        variants.erase(found);
    }
}

// The `limit` of a listing, or kMaxItems without one. False for anything that is not a number from 1 to kMaxItems.
bool ReadLimit(const HttpRequest& request, size_t& limit) {
    limit = kMaxItems;
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* text = FindParameter(pairs, kLimitParameter);
    if (text == nullptr)
        return true;
    if (!detail::AllDigits(*text) || text->size() > 5)
        return false;
    limit = static_cast<size_t>(detail::Number(*text));
    return limit >= 1 && limit <= kMaxItems;
}

void WriteItem(JsonWriter& writer, const Item& item) {
    writer.BeginObject();
    writer.Key("kind");
    writer.String(WordOf(item.kind));
    writer.Key("folder");
    writer.String(item.folder);
    writer.Key("name");
    writer.String(item.name);
    writer.Key("path");
    writer.String(item.path);
    writer.Key("size");
    writer.Unsigned(item.size);
    if (item.has_capture) {
        writer.Key("capturedMs");
        writer.Integer(item.captured);
    }
    if (item.modified > 0) {
        writer.Key("modifiedMs");
        writer.Integer(item.modified);
    }
    if (item.network) {
        writer.Key("network");
        writer.Bool(true);
    }
    if (item.in_progress) {
        writer.Key("inProgress");
        writer.Bool(true);
    }
    if (item.has_pair) {
        writer.Key("pair");
        writer.BeginObject();
        writer.Key("name");
        writer.String(item.pair_name);
        writer.Key("path");
        writer.String(item.pair_path);
        writer.Key("size");
        writer.Unsigned(item.pair_size);
        writer.EndObject();
    }
    writer.EndObject();
}

// The owner of the handle whose lifetime this file owns: the file the agent leased for one picture read.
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

// The agent's open_for_read answer, as far as this route reads it: the handle value. The content type is the agent's
// guess at a container, and this address answers the type its own extension rule named.
bool ReadOpenAnswer(const agent::AgentFrame& reply, int64_t& handle) {
    if (reply.fields.size() != 2 || reply.strings.size() != 2)
        return false;
    if (reply.fields[0] <= 0)
        return false;
    handle = reply.fields[0];
    return true;
}

}  // namespace

WebUiLibraryRoutes::WebUiLibraryRoutes(RuntimeFacade& runtime, LogSink log)
    : runtime_(runtime), log_(std::move(log)) {}

bool WebUiLibraryRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    const bool read = request.method == "GET" || request.method == "HEAD";
    if (path == kListRoute || path == kInfoRoute || path == kImageRoute) {
        if (!read) {
            WriteFailure(out, 405, "method_not_allowed", "This address only answers GET.");
            return true;
        }
        if (path == kListRoute)
            HandleList(request, out);
        else if (path == kInfoRoute)
            HandleInfo(request, out);
        else
            HandleImage(request, out);
        return true;
    }
    if (path != kRenameRoute && path != kRecycleRoute && path != kRevealRoute && path != kOpenRoute)
        return false;
    if (request.method != "POST") {
        WriteFailure(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    if (path == kRenameRoute)
        HandleRename(request, out);
    else if (path == kRecycleRoute)
        HandleRecycle(request, out);
    else if (path == kRevealRoute)
        HandleReveal(request, out);
    else
        HandleOpen(request, out);
    return true;
}

void WebUiLibraryRoutes::HandleList(const HttpRequest& request, HttpResponse& out) {
    size_t limit = kMaxItems;
    if (!ReadLimit(request, limit)) {
        WriteFailure(out, 400, kInvalidRequestCode,
                     "\"limit\" must be a number from 1 to " + std::to_string(kMaxItems) + ".");
        return;
    }
    // The agent hands a folder out newest file first, so a caller that shows a few needs only the pages that hold them.
    // A screenshot saved as HDR and SDR is one item and two files.
    const int max_pages = (std::min)(
        kMaxFolderPages, static_cast<int>((2 * limit - 1) / static_cast<size_t>(kFolderPageEntries)) + 1);
    // The folders are the settings', never a query's: this address lists the three of them and cannot be pointed at
    // another.
    SettingsPaths paths;
    if (!runtime_.ResolveSettingsPaths(paths)) {
        JsonWriter writer(256);
        writer.BeginObject();
        writer.Key("available");
        writer.Bool(false);
        writer.Key("message");
        writer.String("Capture Engine does not know where your media is.");
        writer.EndObject();
        WriteJson(out, writer);
        out.status = 200;
        return;
    }
    std::vector<FolderPlan> plans;
    AddFolderPlan(plans, paths.output_dir, /*recordings=*/true, /*replays=*/false, /*screenshots=*/false);
    AddFolderPlan(plans, paths.replay_dir, /*recordings=*/false, /*replays=*/true, /*screenshots=*/false);
    AddFolderPlan(plans, paths.screenshot_dir, /*recordings=*/false, /*replays=*/false, /*screenshots=*/true);
    if (plans.empty()) {
        JsonWriter writer(256);
        writer.BeginObject();
        writer.Key("available");
        writer.Bool(false);
        writer.Key("message");
        writer.String("The settings name no folder your recordings, replays or screenshots are in.");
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
    std::vector<Item> items;
    std::vector<Item> pictures;
    bool truncated = false;
    // A folder that cannot be read - a server that is off, most often - leaves the files of the others on the page, and
    // its sentence goes with them. Only when no folder answered is the refusal the whole answer.
    size_t unread = 0;
    std::string problem;
    int writing = -1;  // whether the runtime may be writing a staging file: -1 until a staging file asks
    size_t staging = 0;
    for (const FolderPlan& plan : plans) {
        const std::string leaf = LeafOf(plan.folder);
        int64_t cursor = 0;
        bool more = false;
        bool network = false;
        for (int page = 0; page < max_pages; ++page) {
            std::vector<agent::AgentListEntry> entries;
            int64_t next = 0;
            bool refused = false;
            HttpResponse failure;
            if (!AskPage(*link, NextRequestId(), plan.folder, cursor, entries, network, more, next, refused, failure)) {
                ++unread;
                if (!refused || unread == plans.size()) {
                    out = std::move(failure);
                    return;
                }
                problem = "The folder \"" + leaf + "\" could not be read, so its files are missing here.";
                more = false;
                break;
            }
            for (const agent::AgentListEntry& entry : entries) {
                // A folder entry, a name longer than the wire can carry or a name this build cannot hand back are all
                // left out: the page lists media, and a name it cannot word is one a mutation could not name either.
                if (!entry.file || entry.name.size() > kMaxNameBytes)
                    continue;
                if (IsImageName(entry.name)) {
                    if (!plan.screenshots)
                        continue;
                    Item picture;
                    picture.kind = FolderKind::Screenshots;
                    picture.folder = leaf;
                    picture.name = entry.name;
                    picture.path = JoinFolder(plan.folder, entry.name);
                    picture.size = entry.size;
                    picture.hdr = HasSuffix(entry.name, kHdrSuffix);
                    picture.stem = StemOf(entry.name);
                    picture.has_capture = ParseCaptureTime(entry.name, picture.captured);
                    picture.modified = entry.modified_unix_ms;
                    picture.network = network;
                    pictures.push_back(std::move(picture));
                    continue;
                }
                if (!IsVideoName(entry.name) || (!plan.recordings && !plan.replays))
                    continue;
                Item item;
                // One folder can serve both video kinds (the replay folder defaults to the output folder), and the
                // runtime is what tells them apart: a saved replay's name carries the `_replay` prefix suffix.
                item.kind = !plan.recordings || (plan.replays && IsReplayName(entry.name)) ? FolderKind::Replays
                                                                                           : FolderKind::Recordings;
                item.folder = leaf;
                item.name = entry.name;
                item.path = JoinFolder(plan.folder, entry.name);
                item.size = entry.size;
                item.has_capture = ParseCaptureTime(entry.name, item.captured);
                item.modified = entry.modified_unix_ms;
                item.network = network;
                if (IsStagingName(entry.name)) {
                    // Asked once per listing, and only when a staging file is there at all.
                    if (writing < 0)
                        writing = RuntimeMayBeWritingCaptures(runtime_) ? 1 : 0;
                    item.in_progress = writing == 1;
                    ++staging;
                }
                items.push_back(std::move(item));
            }
            if (!more)
                break;
            if (next <= cursor) {
                // A cursor that does not move would make this route ask the same page forever: the listing is what it
                // has, and it says so.
                truncated = true;
                break;
            }
            cursor = next;
        }
        // The page budget ended with pages left in this folder.
        if (more)
            truncated = true;
    }
    // A staging file while nothing is written is one a failed publication left behind: worth one line per listing that
    // sees it, which is a person's action and never a timer.
    if (staging > 0 && log_) {
        log_(writing == 1 ? 0 : 1, "[WebUI.Library] listing staging_files=" + std::to_string(staging) +
                                       (writing == 1 ? " in_progress" : " left_behind (nothing is being written)"));
    }
    PairHdrVariants(pictures);
    for (Item& picture : pictures) {
        if (!picture.consumed)
            items.push_back(std::move(picture));
    }
    std::stable_sort(items.begin(), items.end(),
                     [](const Item& left, const Item& right) { return MomentOf(left) > MomentOf(right); });
    if (items.size() > limit) {
        items.resize(limit);
        truncated = true;
    }

    JsonWriter writer(1024 + items.size() * 192);
    writer.BeginObject();
    writer.Key("available");
    writer.Bool(true);
    writer.Key("truncated");
    writer.Bool(truncated);
    if (!problem.empty()) {
        writer.Key("problem");
        writer.String(problem);
    }
    writer.Key("items");
    writer.BeginArray();
    for (const Item& item : items)
        WriteItem(writer, item);
    writer.EndArray();
    writer.EndObject();
    WriteJson(out, writer);
    out.status = 200;
}

void WebUiLibraryRoutes::HandleInfo(const HttpRequest& request, HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* path = FindParameter(pairs, kPathParameter);
    if (path == nullptr || path->empty() || path->size() > kMaxPathBytes) {
        WriteFailure(out, 400, kInvalidRequestCode, "Name the recording with a \"path\" that is an absolute path.");
        return;
    }
    if (IsCaptureBeingWritten(runtime_, *path)) {
        WriteInProgress(out, log_, "info", *path);
        return;
    }
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame probe = agent::MakeAgentRequest(agent::AgentOp::ProbeMedia, NextRequestId());
    probe.strings.push_back(*path);
    const agent::AgentFrame reply = link->Call(probe);
    // Every refusal this op words is about the file, so it reaches the page as a 404 with the agent's own sentence.
    if (!Answered(reply, 404, kMediaUnavailableCode, "That file could not be read (access denied or unavailable).", out))
        return;
    if (reply.fields.size() != 6 || reply.strings.size() < 2 ||
        reply.strings.size() > 2 + agent::kMaxAudioTracks) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    const int64_t duration_ms = reply.fields[0];
    const int64_t width = reply.fields[1];
    const int64_t height = reply.fields[2];
    const int64_t video = reply.fields[3];
    const int64_t audio = reply.fields[4];
    const int64_t track_count = reply.fields[5];
    if (duration_ms < 0 || width < 0 || height < 0 || (video != 0 && video != 1) || (audio != 0 && audio != 1) ||
        track_count < 0 || track_count > static_cast<int64_t>(agent::kMaxAudioTracks) ||
        reply.strings.size() != 2 + static_cast<size_t>(track_count) || (audio == 0 && track_count != 0)) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    std::string container = reply.strings[1];
    if (container.size() > kMaxContainerBytes) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    for (const char character : container) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20 || byte == 0x7f) {
            WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
            return;
        }
    }
    // The tracks the probe reported, in the file's own order: the page's switcher is built from these and the ordinal is
    // what it hands back to the segment route.
    std::vector<AudioTrack> tracks;
    tracks.reserve(static_cast<size_t>(track_count));
    for (size_t index = 0; index < static_cast<size_t>(track_count); ++index) {
        AudioTrack track;
        if (!agent::ReadAudioTrackRecord(reply.strings[2 + index], track) ||
            track.ordinal != static_cast<int64_t>(index)) {
            WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
            return;
        }
        tracks.push_back(std::move(track));
    }
    JsonWriter writer(320);
    writer.BeginObject();
    writer.Key("container");
    writer.String(container);
    writer.Key("durationMs");
    writer.Integer(duration_ms);
    writer.Key("width");
    writer.Integer(width);
    writer.Key("height");
    writer.Integer(height);
    writer.Key("video");
    writer.Bool(video == 1);
    writer.Key("audio");
    writer.Bool(audio == 1);
    writer.Key("audioTracks");
    writer.BeginArray();
    for (const AudioTrack& track : tracks) {
        writer.BeginObject();
        writer.Key("index");
        writer.Integer(track.ordinal);
        writer.Key("codec");
        writer.String(track.codec);
        writer.Key("channels");
        writer.Integer(track.channels);
        writer.Key("sampleRate");
        writer.Integer(track.sample_rate);
        writer.Key("language");
        writer.String(track.language);
        writer.Key("title");
        writer.String(track.title);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteJson(out, writer);
    out.status = 200;
}

void WebUiLibraryRoutes::HandleImage(const HttpRequest& request, HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* path = FindParameter(pairs, kPathParameter);
    if (path == nullptr || path->empty() || path->size() > kMaxPathBytes) {
        WriteFailure(out, 400, kInvalidRequestCode, "Name the picture with a \"path\" that is an absolute path.");
        return;
    }
    // The type comes from the extension this address validated, never from a reply's claim: the page asked for a
    // picture, and a path to anything else is refused before the agent is asked to open it.
    const char* content_type = PictureContentType(*path);
    if (content_type == nullptr) {
        WriteFailure(out, 415, kUnsupportedTypeCode,
                     "This address serves the PNG, JPEG and AVIF pictures of your media.");
        return;
    }
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame open_request = agent::MakeAgentRequest(agent::AgentOp::OpenForRead, NextRequestId());
    open_request.fields.push_back(0);
    open_request.strings.push_back(*path);
    const agent::AgentFrame open_reply = link->Call(open_request);
    if (!Answered(open_reply, 404, kMediaUnavailableCode, "That picture could not be opened as the person at the desk.",
                  out))
        return;
    int64_t opened = 0;
    if (!ReadOpenAnswer(open_reply, opened)) {
        WriteFailure(out, 502, kLibraryUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    FileHandle file = Adopt(link->DuplicateFileHandle(opened));
    if (!file) {
        WriteFailure(out, 502, kImageReadFailedCode, "The server could not take the agent's file over.");
        return;
    }
    uint64_t size = 0;
    if (!SizeOf(file.get(), size)) {
        WriteFailure(out, 500, kImageReadFailedCode, "That picture's length could not be read.");
        return;
    }
    if (size == 0) {
        WriteFailure(out, 500, kImageReadFailedCode, "That picture file is empty.");
        return;
    }
    if (size > kMaxImageBytes) {
        WriteFailure(out, 413, kImageTooLargeCode,
                     "That picture is " + std::to_string(size) + " bytes, and this page reads up to " +
                         std::to_string(kMaxImageBytes) + ".");
        return;
    }
    std::string body;
    if (!ReadAll(file.get(), size, body)) {
        // The file shrank, or the kernel refused past the first byte: an answer whose length promises bytes this body
        // does not carry is worse than a sentence.
        WriteFailure(out, 500, kImageReadFailedCode, "The picture changed while it was being read.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", content_type);
    const std::string* version = FindParameter(pairs, kVersionParameter);
    if (version != nullptr && !version->empty()) {
        // A response that sets its cache rule is one the server leaves alone, so it takes the server's other headers
        // here.
        out.SetHeader("Cache-Control", kVersionedImageCacheControl);
        ApplySecurityHeaders(out, /*cache_control_no_store=*/false, /*cache_control_immutable=*/false);
    }
    out.body = std::move(body);
}

}  // namespace ce::frontend::webui
