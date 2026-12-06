// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_discovery_ops.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/discovery_exe.h"
#include "frontend/agent/discovery_sources.h"
#include "frontend/webui/webui_json.h"

namespace ce::frontend::agent {
namespace {

// The wire's rule for a string, from the codec's side: well-formed UTF-8, no interior NUL, and inside the bound this
// frame declares. Checked here rather than left to EncodeAgentFrame, because a reply the codec refuses never leaves
// the agent - the page would wait for a frame and hear the pipe close instead of reading a page with one game fewer.
bool Travels(std::string_view text, size_t bound) {
    return text.size() <= bound && text.find('\0') == std::string_view::npos &&
           ::ce::frontend::webui::IsValidUtf8(text);
}

// `a` comes strictly before `b`, compared ordinally without case: the same rule the scan's own listings use, so a page
// does not depend on the order a store's metadata happened to be read in. CompareStringOrdinal answers 0 for a string
// it cannot compare (a lone surrogate, for instance) and the code units decide such a pair instead, which keeps the
// comparison a total order - and therefore keeps two pages of one scan two slices of one list.
bool LessOrdinalNoCase(std::wstring_view left, std::wstring_view right) {
    const int verdict = CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                             static_cast<int>(right.size()), TRUE);
    if (verdict != 0)
        return verdict == CSTR_LESS_THAN;
    return left < right;
}

bool EqualsOrdinalNoCase(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

}  // namespace

AgentDiscoveryOps::AgentDiscoveryOps(DiscoveryAccess& access, DiscoveryCache& cache, DiscoveryLimiter& limiter,
                                     AgentDiscoveryOpsOptions options)
    : access_(access), cache_(cache), limiter_(limiter), options_(std::move(options)) {}

void AgentDiscoveryOps::Install(AgentService& service) {
    service.SetHandler(AgentOp::DiscoverGames, [this](const AgentFrame& request) { return DiscoverGames(request); });
    service.SetHandler(AgentOp::FindGameExecutable,
                       [this](const AgentFrame& request) { return FindGameExecutable(request); });
}

int64_t AgentDiscoveryOps::NowMs() const {
    if (options_.now_ms)
        return options_.now_ms();
    return static_cast<int64_t>(GetTickCount64());
}

AgentFrame AgentDiscoveryOps::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                                    std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

void AgentDiscoveryOps::LogRefusal(const AgentFrame& request, const char* reason) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    // The gate is measured on the clock it is handed; without one the elapsed time would always be zero and a refused
    // op would log once per reason for the whole session instead of once per reason and minute.
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, reason, NowMs());
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + std::string(reason) +
                        ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentDiscoveryOps::Refuse(const AgentFrame& request, const char* reason, std::string sentence) {
    LogRefusal(request, reason);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

void AgentDiscoveryOps::BuildPage(const DiscoveryResult* result, int64_t generation, bool& restarted) {
    restarted = false;
    // The list and the generation it was derived from travel together: a cursor is a position in one list, and a
    // generation this memo was not built from means the caller's cursor names a position in a list that no longer
    // exists. That is the restart, and it is the only case in which a cursor is not honoured.
    if (page_valid_ && generation == page_generation_)
        return;
    page_.clear();
    page_generation_ = generation;
    page_valid_ = true;
    restarted = true;
    if (result == nullptr)
        return;

    size_t dropped = 0;
    for (const DiscoveredGame& game : result->games) {
        if (game.executable.empty()) {
            ++dropped;
            continue;
        }
        PageEntry entry;
        entry.executable = game.executable;
        const std::string executable = Utf8FromWide(game.executable);
        // A game the scan named no display name for is named by its folder, exactly as the scan does it, so the page
        // always has a label to show.
        entry.display_name =
            game.display_name.empty() ? Utf8FromWide(LastPathComponent(game.executable)) : game.display_name;
        entry.label = WideFromUtf8(entry.display_name);
        // One entry, two strings: the five-part record and the name. The name may hold '|' and the five parts may not,
        // which is why it is a string of its own rather than a sixth part a reader would have to guess the end of.
        entry.record = executable + "|" + game.selector + "|" + LauncherName(game.launcher) + "|" +
                       SafetySuggestionName(game.safety) + "|" + game.safety_marker;
        // The one case this page cannot serve: a record the codec would refuse. An executable that is not text, a name
        // that is not UTF-8, holds a NUL or is over the row's per-string bound - each of them makes the whole reply a
        // frame the reader drops, so the entry goes and the rest of the page arrives.
        if (executable.empty() || !Travels(entry.display_name, kMaxGameRecordBytes) ||
            !Travels(entry.record, kMaxGameRecordBytes)) {
            ++dropped;
            continue;
        }
        // Deduped without case on the executable, first record wins. The scan appends one launcher's records after
        // another in the launcher's enum order, so "first" is the lowest launcher that named this executable, which is
        // the one whose own metadata is the stronger claim. A record that could not travel is not an entry, so it does
        // not shadow a later launcher's copy of the same game.
        const bool already = std::any_of(page_.begin(), page_.end(), [&entry](const PageEntry& other) {
            return EqualsOrdinalNoCase(other.executable, entry.executable);
        });
        if (already)
            continue;
        page_.push_back(std::move(entry));
    }
    // The page's order, not the scan's: a cursor has to mean the same position twice, and the scan's order is the
    // order the machine answered in. The name first because that is what a person reads the page by, the executable
    // second because two games can share a name and the order still has to be total.
    std::sort(page_.begin(), page_.end(), [](const PageEntry& left, const PageEntry& right) {
        if (LessOrdinalNoCase(left.label, right.label))
            return true;
        if (LessOrdinalNoCase(right.label, left.label))
            return false;
        return LessOrdinalNoCase(left.executable, right.executable);
    });
    // One counted line, once per derivation: a page that silently shows fewer games than the scan found is worse than
    // one that says it left some out, and a line per page would repeat the same count for every redraw. The line names
    // what the derivation dropped and not one of its three causes - an empty executable, a name the codec refuses and
    // a record it refuses all land in this count.
    if (dropped > 0 && options_.log) {
        options_.log(1, "[WebUI.Discovery] page: " + std::to_string(dropped) +
                            " left out (a name or a record the wire cannot carry)");
    }
}

AgentFrame AgentDiscoveryOps::DiscoverGames(const AgentFrame& request) {
    if (!HasArguments(request, 3, 0))
        return Refuse(request, "shape", "The request did not carry the page this operation needs.");
    const int64_t cursor = request.fields[0];
    const int64_t page_size = request.fields[1];
    const int64_t flags = request.fields[2];
    if (cursor < 0)
        return Refuse(request, "cursor", "A page cursor is never negative.");
    if (page_size < 1 || page_size > static_cast<int64_t>(kMaxGamePageEntries)) {
        return Refuse(request, "page_size",
                      "A page holds between 1 and " + std::to_string(kMaxGamePageEntries) + " games.");
    }
    if ((flags & ~int64_t{1}) != 0) {
        return Refuse(request, "flags",
                      "This build has one discover flag: 1 walks the machine again, 0 answers the scan already made.");
    }
    // Flags 0 answers the cache and never walks. A process that has not scanned yet therefore answers an empty page
    // with generation 0 rather than starting a walk nobody asked for, and a redraw after a scan costs no file system
    // access at all - which is the whole reason the walk is a flag and not what this op always does.
    const DiscoveryResult* result = nullptr;
    if ((flags & 1) != 0)
        result = &cache_.Refresh(true);
    else if (cache_.cached())
        result = &cache_.Refresh(false);
    // A generation names a list only while the cache still holds the scan it counts. Invalidate drops the result and
    // leaves the count where it was, so reporting that count beside the empty page it must answer would say "scan N
    // listed nothing" about a scan that listed games - and the memo, keyed on that same generation, would go on serving
    // the dropped scan's list and total beside a reason read from the result that is no longer there. No cached result
    // is generation 0: the same answer a process that never scanned gives, and a generation none of the lists a page
    // has been shown was built from - so the memo is rebuilt and its list, total and reason are all this state's.
    const int64_t generation = cache_.cached() ? static_cast<int64_t>(cache_.scans()) : 0;

    bool restarted = false;
    BuildPage(result, generation, restarted);
    size_t begin = page_.size();
    if (restarted)
        begin = 0;
    else if (static_cast<size_t>(cursor) < page_.size())
        begin = static_cast<size_t>(cursor);

    const size_t want = static_cast<size_t>(page_size);
    std::vector<std::string> strings;
    size_t next = begin;
    // The page's count, not the frame's length: the static_assert beside kMaxGamePageEntries is the arithmetic that a
    // maximal page fits one frame, so the caller's page size is the only thing that shortens a page, and `more` says so
    // when there is more of the list than this page carried.
    while (next < page_.size() && next - begin < want) {
        strings.push_back(page_[next].record);
        strings.push_back(page_[next].display_name);
        ++next;
    }
    const size_t count = strings.size() / 2;
    const bool more = next < page_.size();
    // A cursor past the end answers an empty last page, like list_folder: the list shrank between two requests, which
    // is ordinary (a game was uninstalled while the page was open) and not a failure to clamp into a page the caller
    // could not detect.
    return Reply(request,
                 {more ? static_cast<int64_t>(next) : 0, static_cast<int64_t>(count), more ? 1 : 0,
                  static_cast<int64_t>(result ? result->stop_reason : LimitReason::None),
                  static_cast<int64_t>(page_.size()), generation},
                 std::move(strings));
}

AgentFrame AgentDiscoveryOps::FindGameExecutable(const AgentFrame& request) {
    if (!HasArguments(request, 1, 1))
        return Refuse(request, "shape", "The request did not carry the folder this operation needs.");
    // There are no flags in this build, and an op that quietly ignored one would be answering a request it did not
    // perform.
    if (request.fields[0] != 0)
        return Refuse(request, "flags", "This build has no find flags; 0 is the only value it performs.");
    const std::wstring folder = WideFromUtf8(request.strings[0]);
    if (folder.empty())
        return Refuse(request, "encode", "The folder could not be read as text Windows can use.");
    // A budget of its own, over the same counters and the same cancel rule as the scan's: a page that asks about a
    // hundred folders must not be told the hundredth cannot be walked because the first one spent the scan's budget or
    // its five seconds, and a cancelled agent must stop this walk at the same checked points it stops a scan.
    DiscoveryLimiter limiter = limiter_.Fresh();
    const ExeChoice choice = ChooseGameExecutable(folder, {}, access_, limiter);
    if (choice.rule == ExeRule::None) {
        return Refuse(request, "no_executable",
                      "No game executable was found (" +
                          (choice.reason.empty() ? std::string("the folder holds none") : choice.reason) + ").");
    }
    std::string executable = Utf8FromWide(choice.path);
    if (executable.empty())
        return Refuse(request, "encode", "The executable could not be described to the page.");
    const SafetyAdvice advice = SuggestSafety(choice.marker, choice.marker_name);
    // Four strings even when the walk met no marker: the reply's shape is one shape, and an empty name and an empty
    // sentence say "no suggestion" without the page having to read a missing string as a missing answer.
    return Reply(request,
                 {static_cast<int64_t>(choice.rule), static_cast<int64_t>(advice.suggestion)},
                 {std::move(executable), Utf8FromWide(LastPathComponent(choice.path)),
                  Utf8FromWide(choice.marker_name), advice.reason});
}

}  // namespace ce::frontend::agent
