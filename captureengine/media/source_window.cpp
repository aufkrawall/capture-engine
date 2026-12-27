#include "source_window.h"

#include "media_main_internal.h"

HWND WindowOfSource(const SourcePresentation& source) {
    if (!source.source)
        return nullptr;
    // Handles outlive their windows and are handed out again, so the owner is checked. A split renderer presents in its
    // client's window.
    const HWND reported = static_cast<HWND>(LongToHandle(static_cast<LONG>(source.window)));
    DWORD owner = 0;
    if (reported && GetWindowThreadProcessId(reported, &owner) != 0 &&
        (owner == source.source.pid || owner == source.rendererPid)) {
        return reported;
    }
    return GetMainWindowForProcess(source.source.pid);
}

HWND ScreenCaptureWindowOfSource(const SourcePresentation& source) {
    const HWND presents = WindowOfSource(source);
    const HWND window = presents ? GetAncestor(presents, GA_ROOT) : nullptr;
    if (window && IsWindowVisible(window))
        return window;
    return source.source ? GetMainWindowForProcess(source.source.pid) : nullptr;
}

HMONITOR MonitorOfSource(const SourcePresentation& source) {
    const HWND window = WindowOfSource(source);
    return window ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : nullptr;
}
