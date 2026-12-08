// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The two agent reads of webui_agent_reads.h: a folder's entries and a file's tail.
#include "frontend/webui/webui_agent_reads.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::webui {
namespace {

// A page is the agent's own bound: one string per entry plus the folder they came from.
constexpr int64_t kPageEntries = static_cast<int64_t>(agent::kMaxStrings) - 1;
// How many pages one listing may take before it says it is cut.
constexpr int kMaxPages = 16;

uint32_t NextRequestId() {
    static std::atomic<uint32_t> next{0x5A000000u};
    return next.fetch_add(1);
}

AgentReadResult OutcomeOf(const agent::AgentFrame& reply) {
    AgentReadResult result;
    if (reply.status == agent::AgentStatus::Ok) {
        result.outcome = AgentReadOutcome::Ok;
        return result;
    }
    result.sentence = reply.strings.empty() ? std::string() : reply.strings.front();
    switch (reply.status) {
        case agent::AgentStatus::Unavailable:
            result.outcome = AgentReadOutcome::NoAgent;
            break;
        case agent::AgentStatus::NotImplementedInThisBuild:
            result.outcome = AgentReadOutcome::NotImplemented;
            break;
        default:
            result.outcome = AgentReadOutcome::Refused;
            break;
    }
    return result;
}

// "name|size|D" or "name|size|F" (agent_protocol.cpp, list_folder).
bool ParseEntry(std::string_view record, AgentFolderEntry& out) {
    const size_t second = record.rfind('|');
    if (second == std::string_view::npos || second == 0)
        return false;
    const size_t first = record.rfind('|', second - 1);
    if (first == std::string_view::npos || first == 0)
        return false;
    const std::string_view size_text = record.substr(first + 1, second - first - 1);
    const std::string_view kind = record.substr(second + 1);
    if (size_text.empty() || size_text.size() > 19 || (kind != "F" && kind != "D"))
        return false;
    uint64_t size = 0;
    for (const char character : size_text) {
        if (character < '0' || character > '9')
            return false;
        size = size * 10 + static_cast<uint64_t>(character - '0');
    }
    out.name.assign(record.substr(0, first));
    out.size = size;
    out.file = kind == "F";
    return true;
}

AgentReadResult Unreadable() {
    AgentReadResult result;
    result.outcome = AgentReadOutcome::Unreadable;
    return result;
}

}  // namespace

AgentReadResult ListAgentFolder(agent::AgentLink* link, const std::string& folder, size_t max_entries,
                                std::vector<AgentFolderEntry>& out, bool& truncated) {
    out.clear();
    truncated = false;
    if (link == nullptr) {
        AgentReadResult result;
        result.outcome = AgentReadOutcome::NoAgent;
        return result;
    }
    int64_t cursor = 0;
    for (int page = 0; page < kMaxPages; ++page) {
        agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::ListFolder, NextRequestId());
        request.fields = {cursor, kPageEntries};
        request.strings = {folder};
        const agent::AgentFrame reply = link->Call(request);
        AgentReadResult result = OutcomeOf(reply);
        if (result.outcome != AgentReadOutcome::Ok)
            return result;
        if (reply.fields.size() != 3 || reply.strings.empty())
            return Unreadable();
        const int64_t next = reply.fields[0];
        const int64_t count = reply.fields[1];
        const bool more = reply.fields[2] == 1;
        if (next < 0 || count < 0 || count > kPageEntries || reply.strings.size() != static_cast<size_t>(count) + 1)
            return Unreadable();
        for (size_t index = 1; index < reply.strings.size(); ++index) {
            AgentFolderEntry entry;
            if (!ParseEntry(reply.strings[index], entry))
                return Unreadable();
            if (out.size() == max_entries) {
                truncated = true;
                return result;
            }
            out.push_back(std::move(entry));
        }
        if (!more)
            return result;
        if (next <= cursor) {
            truncated = true;
            return result;
        }
        cursor = next;
    }
    truncated = true;
    AgentReadResult result;
    result.outcome = AgentReadOutcome::Ok;
    return result;
}

AgentReadResult ReadAgentFileTail(agent::AgentLink* link, const std::string& path, uint64_t max_bytes,
                                  std::string& body, uint64_t& size, bool& cut) {
    body.clear();
    size = 0;
    cut = false;
    if (link == nullptr) {
        AgentReadResult result;
        result.outcome = AgentReadOutcome::NoAgent;
        return result;
    }
    agent::AgentFrame request = agent::MakeAgentRequest(agent::AgentOp::OpenForRead, NextRequestId());
    request.fields = {0};
    request.strings = {path};
    const agent::AgentFrame reply = link->Call(request);
    AgentReadResult result = OutcomeOf(reply);
    if (result.outcome != AgentReadOutcome::Ok)
        return result;
    if (reply.fields.size() != 2 || reply.fields[0] <= 0)
        return Unreadable();
    HANDLE file = link->DuplicateFileHandle(reply.fields[0]);
    if (file == nullptr || file == INVALID_HANDLE_VALUE)
        return Unreadable();
    LARGE_INTEGER length{};
    bool ok = GetFileSizeEx(file, &length) != 0 && length.QuadPart >= 0;
    if (ok) {
        size = static_cast<uint64_t>(length.QuadPart);
        const uint64_t start = size > max_bytes ? size - max_bytes : 0;
        cut = start != 0;
        LARGE_INTEGER offset{};
        offset.QuadPart = static_cast<LONGLONG>(start);
        ok = SetFilePointerEx(file, offset, nullptr, FILE_BEGIN) != 0;
        if (ok) {
            body.resize(static_cast<size_t>(size - start));
            size_t done = 0;
            while (ok && done < body.size()) {
                DWORD read = 0;
                const DWORD want = static_cast<DWORD>(std::min<size_t>(body.size() - done, 1u << 20));
                ok = ReadFile(file, body.data() + done, want, &read, nullptr) != 0;
                if (ok && read == 0)
                    break;  // the file shrank under the read: what was read is still the file's end
                done += read;
            }
            body.resize(done);
        }
    }
    CloseHandle(file);
    if (!ok)
        return Unreadable();
    if (cut) {
        // A cut body starts at the next whole line, so the first line on the page is not half of one.
        const size_t line = body.find('\n');
        body.erase(0, line == std::string::npos ? 0 : line + 1);
    }
    return result;
}

}  // namespace ce::frontend::webui
