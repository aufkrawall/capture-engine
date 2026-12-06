#pragma once

// What the overlay renderer may ask of the process that hosts it.
//
// CustomOverlay::Renderer is UI, not process plumbing: it draws geometry and formats a handful of
// diagnostics lines, and it has no business reaching into hook/runtime/hook_common.h for a log file
// or for the hook's shutdown flag. Those two facts (where a line goes, whether this process is
// already tearing down) belong to whoever instantiates the renderer, so they are installed here at
// init and the renderer only asks.
//
// The defaults are the contract that lets the renderer run anywhere: with no sink installed a line
// is dropped before it is formatted, and with no liveness query installed the process counts as
// alive, so a renderer nobody wired up still renders and still tears its own resources down.
//
// The interface lives in common/ because both sides need it and neither may own the other: the
// hook installs the real sink and its own shutdown flag, and the runtime will install its own for
// the settings preview once the renderer moves to common/overlay/. A hook/ header could not serve
// the runtime (common/ and runtime/ never include hook/).

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string>

namespace ce::overlay_renderer_seams {

// Receives one fully formatted line, without a trailing newline. The installer decides what a line
// means (a direct log record, a console print, nothing at all) and owns its rate limiting: the
// renderer only calls, and only for events it already rate-limited itself.
using LogSink = void (*)(const char* line);

// Answers "is this process on its way out". The renderer asks before releasing GPU resources from
// a destructor, because an exiting process has already torn the device down under it.
using ProcessAliveQuery = bool (*)();

namespace detail {

// Relaxed enough to read per emitted line, ordered enough that an installer's own state (the log
// file it forwards to) is visible to whoever calls the sink afterwards. Null is the uninstalled
// state and needs no separate flag.
inline std::atomic<LogSink> g_LogSink{nullptr};
inline std::atomic<ProcessAliveQuery> g_ProcessAliveQuery{nullptr};

// Lines above this are formatted twice instead of allocated every time: every line the renderer
// emits today is a diagnostics summary far below it.
inline constexpr size_t kStackLineBytes = 512;

}  // namespace detail

// nullptr uninstalls, which is also the state before any installer runs.
inline void InstallLogSink(LogSink sink) {
    detail::g_LogSink.store(sink, std::memory_order_release);
}

inline bool HasLogSink() {
    return detail::g_LogSink.load(std::memory_order_acquire) != nullptr;
}

// nullptr uninstalls and restores the "assume the process is alive" default.
inline void InstallProcessAliveQuery(ProcessAliveQuery query) {
    detail::g_ProcessAliveQuery.store(query, std::memory_order_release);
}

inline bool ProcessAlive() {
    const ProcessAliveQuery query = detail::g_ProcessAliveQuery.load(std::memory_order_acquire);
    // Nothing installed is not an error: a renderer used outside the hook has no teardown to skip.
    return !query || query();
}

// Formats like printf and hands the result to the installed sink. With no sink installed nothing is
// formatted and nobody is called, so an unsupervised renderer is silent instead of allocating or
// writing on every draw. The format attribute sits on this declaration rather than on the definition
// below, because GCC accepts it in that position only and clang treats the two as the same check.
void LogLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

inline void LogLine(const char* fmt, ...) {
    const LogSink sink = detail::g_LogSink.load(std::memory_order_acquire);
    if (!sink || !fmt)
        return;

    char line[detail::kStackLineBytes];
    va_list args;
    va_start(args, fmt);
    // Returns the length the line needs, not the length it wrote: one pass sizes and fills the
    // common case, and only a line that did not fit is formatted again.
    const int length = std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (length < 0)
        return;
    if (static_cast<size_t>(length) < sizeof(line)) {
        sink(line);
        return;
    }

    std::string wide(static_cast<size_t>(length), '\0');
    va_start(args, fmt);
    std::vsnprintf(wide.data(), wide.size() + 1, fmt, args);
    va_end(args);
    sink(wide.c_str());
}

}  // namespace ce::overlay_renderer_seams
