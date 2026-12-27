#include "display_timing_presenters.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <iterator>
#include <utility>

#include "common/logging/logging.h"

namespace display_timing_presenters {
namespace {

// Bridges start their renderer themselves or through one helper; the bound only ends a walk over damaged data.
constexpr int kMaxGenerations = 4;

uint64_t ReadStartTime(uint32_t processId) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return 0;
    FILETIME created = {};
    FILETIME ignored[3] = {};
    const BOOL read = GetProcessTimes(process, &created, &ignored[0], &ignored[1], &ignored[2]);
    CloseHandle(process);
    return read ? (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime : 0;
}

std::string Narrow(const wchar_t* text) {
    char buffer[MAX_PATH * 3] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, static_cast<int>(std::size(buffer)) - 1, nullptr, nullptr);
    return buffer;
}

}  // namespace

uint32_t Window::PresentsOf(uint32_t processId) const {
    const auto found = std::find_if(presenters.begin(), presenters.end(),
                                    [processId](const Presenter& item) { return item.processId == processId; });
    return found == presenters.end() ? 0 : found->presents;
}

Census::Count& Census::CountOf(uint32_t processId) {
    const auto found = std::find_if(counts_.begin(), counts_.end(),
                                    [processId](const Count& item) { return item.processId == processId; });
    if (found != counts_.end())
        return *found;
    if (counts_.size() >= kMaxProcesses)
        return overflow_;
    Count added;
    added.processId = processId;
    counts_.push_back(added);
    return counts_.back();
}

std::optional<Window> Census::TakeWindow(uint64_t nowMs) {
    if (windowStartMs_ == 0) {
        // Whatever was counted before belongs to no window of a known length.
        windowStartMs_ = nowMs;
        counts_.clear();
        return std::nullopt;
    }
    if (nowMs - windowStartMs_ < kWindowMs)
        return std::nullopt;
    Window window;
    window.durationMs = nowMs - windowStartMs_;
    windowStartMs_ = nowMs;
    window.presenters.reserve(counts_.size());
    for (const Count& count : counts_)
        window.presenters.push_back({count.processId, (std::max)(count.runtime, count.packets)});
    counts_.clear();
    return window;
}

ProcessTree::ProcessTree(std::vector<Entry> entries, StartTime startTime)
    : entries_(std::move(entries)), startTime_(std::move(startTime)) {}

ProcessTree ProcessTree::Capture() {
    std::vector<Entry> entries;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry = {};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
            entries.push_back({entry.th32ProcessID, entry.th32ParentProcessID, Narrow(entry.szExeFile)});
        CloseHandle(snapshot);
    }
    return ProcessTree(std::move(entries), &ReadStartTime);
}

const ProcessTree::Entry* ProcessTree::Find(uint32_t processId) const {
    const auto found = std::find_if(entries_.begin(), entries_.end(),
                                    [processId](const Entry& entry) { return entry.processId == processId; });
    return found == entries_.end() ? nullptr : &*found;
}

std::string ProcessTree::NameOf(uint32_t processId) const {
    const Entry* entry = Find(processId);
    return entry ? entry->name : std::string("exited");
}

bool ProcessTree::StartedBy(uint32_t processId, uint32_t ancestor) const {
    if (processId == 0 || ancestor == 0 || processId == ancestor)
        return false;
    uint32_t current = processId;
    for (int generation = 0; generation < kMaxGenerations; ++generation) {
        const Entry* child = Find(current);
        const Entry* parent = child ? Find(child->parentId) : nullptr;
        if (!parent || parent->processId == 0 || parent->processId == current)
            return false;
        const uint64_t childStart = startTime_(child->processId);
        const uint64_t parentStart = startTime_(parent->processId);
        if (childStart == 0 || parentStart == 0 || parentStart > childStart)
            return false;
        if (parent->processId == ancestor)
            return true;
        current = parent->processId;
    }
    return false;
}

void RendererSearch::Resolve(std::vector<DisplayTimingTarget>& targets, const std::optional<Window>& window,
                             uint64_t nowMs) {
    for (auto state = states_.begin(); state != states_.end();) {
        const bool wanted = std::any_of(targets.begin(), targets.end(), [&](const DisplayTimingTarget& target) {
            return target.sourcePid == state->first && target.rendererPid == 0;
        });
        state = wanted ? std::next(state) : states_.erase(state);
    }
    std::vector<uint32_t> judged;  // two overlays may follow one source
    for (DisplayTimingTarget& target : targets) {
        if (target.sourcePid == 0 || target.rendererPid != 0)
            continue;
        State& state = states_[target.sourcePid];
        if (window && std::find(judged.begin(), judged.end(), target.sourcePid) == judged.end()) {
            Judge(target.sourcePid, state, *window, nowMs);
            judged.push_back(target.sourcePid);
        }
        target.rendererPid = state.renderer;
    }
}

uint32_t RendererSearch::FoundFor(uint32_t sourcePid) const {
    const auto found = states_.find(sourcePid);
    return found == states_.end() ? 0 : found->second.renderer;
}

void RendererSearch::Judge(uint32_t source, State& state, const Window& window, uint64_t nowMs) {
    const uint32_t own = window.PresentsOf(source);
    if (own >= kSustainedPresents) {
        if (state.renderer != 0)
            LogInfo("[DisplayTiming] PID %u presents itself now (%u in the last %llu ms): following it instead of its "
                    "child PID %u",
                    source, own, static_cast<unsigned long long>(kWindowMs), state.renderer);
        state.renderer = 0;
        state.silentGate.Reset();
        return;
    }
    // Only a silent game costs the process list, once per window.
    const ProcessTree tree = capture_();
    if (state.renderer != 0) {
        // A renderer that stops while a level loads is still the renderer.
        if (tree.StartedBy(state.renderer, source))
            return;
        LogInfo("[DisplayTiming] The renderer PID %u of PID %u is gone", state.renderer, source);
        state.renderer = 0;
    }
    if (own != 0)
        return;
    uint32_t others = 0;
    uint32_t otherPresents = 0;
    Presenter renderer;
    for (const Presenter& presenter : window.presenters) {
        if (presenter.presents >= kSustainedPresents && presenter.presents > renderer.presents &&
            tree.StartedBy(presenter.processId, source))
            renderer = presenter;
        ++others;
        otherPresents += presenter.presents;
    }
    if (renderer.processId != 0) {
        state.renderer = renderer.processId;
        LogInfo("[DisplayTiming] PID %u (%s) presents nothing itself; its child PID %u (%s) presented %u times in %llu "
                "ms: display times follow the child",
                source, tree.NameOf(source).c_str(), renderer.processId, tree.NameOf(renderer.processId).c_str(),
                renderer.presents, static_cast<unsigned long long>(kWindowMs));
        return;
    }
    // Why a game has no display times: Windows reports presents of other programs, or of nobody at all.
    const auto verdict = state.silentGate.Observe(others == 0 ? 1 : 2, nowMs);
    if (!verdict)
        return;
    if (others == 0) {
        LogWarn("[DisplayTiming] Windows reports no presents of any program, PID %u (%s) included: its display tracing "
                "gives nothing on this PC at the moment",
                source, tree.NameOf(source).c_str());
    } else {
        LogInfo("[DisplayTiming] Windows reports no presents of PID %u (%s) or of a process it started, but %u of %u "
                "other programs in %llu ms",
                source, tree.NameOf(source).c_str(), otherPresents, others, static_cast<unsigned long long>(kWindowMs));
    }
}

}  // namespace display_timing_presenters
