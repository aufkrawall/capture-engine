#include "hook/overrides/color_calibration_guard.h"

#include <windows.h>

#include <atomic>
#include <iterator>

#include "common/logging/log_meter.h"
#include "hook/hooking/inline_hook.h"
#include "hook/runtime/hook_common.h"
#include "hook/runtime/hook_diag_isolate.h"

namespace ce::color_calibration_guard {
namespace {

using SetDeviceGammaRamp_t = BOOL(WINAPI*)(HDC, LPVOID);
// Both D3DKMT calls take one pointer to a structure CE never changes and return an NTSTATUS.
using D3DKMTGamma_t = LONG(APIENTRY*)(const void*);

constexpr LONG kStatusSuccess = 0;
constexpr LONG kStatusUnsuccessful = static_cast<LONG>(0xC0000001L);

ProcessCalibrationSetting g_setting;

void* volatile g_originalSetDeviceGammaRamp = nullptr;
void* volatile g_originalKmtSetGammaRamp = nullptr;
void* volatile g_originalKmtAdjustGamma = nullptr;

bool ShouldBlock() {
    return g_setting.keep() && !HookIsShuttingDown();
}

// Games may write a ramp every frame during a fade, so one line per change of what is written.
void LogRampWrite(log_meter::ChangeGate& gate, const char* api, const char* ramp, bool blocked) {
    const uint64_t key = reinterpret_cast<uintptr_t>(ramp) * 2 + (blocked ? 1 : 0);
    if (const auto verdict = gate.Observe(key)) {
        HookLogImportant("ColorCalibration: %s by the game %s (ramp=%s)%s", api,
                         blocked ? "blocked" : "passed through", ramp,
                         log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

BOOL WINAPI DetourSetDeviceGammaRamp(HDC dc, LPVOID ramp) {
    static log_meter::ChangeGate gate;
    const bool block = ShouldBlock();
    const char* kind = !ramp ? "none" : IsLinearRamp(static_cast<const uint16_t*>(ramp)) ? "linear" : "custom";
    LogRampWrite(gate, "SetDeviceGammaRamp", kind, block);
    if (block) {
        return TRUE;
    }
    const auto original = reinterpret_cast<SetDeviceGammaRamp_t>(g_originalSetDeviceGammaRamp);
    return original ? original(dc, ramp) : FALSE;
}

LONG KmtGammaWrite(log_meter::ChangeGate& gate, const char* api, void* volatile& originalSlot, const void* args) {
    const bool block = ShouldBlock();
    LogRampWrite(gate, api, "runtime", block);
    if (block) {
        return kStatusSuccess;
    }
    const auto original = reinterpret_cast<D3DKMTGamma_t>(originalSlot);
    return original ? original(args) : kStatusUnsuccessful;
}

LONG APIENTRY DetourKmtSetGammaRamp(const void* args) {
    static log_meter::ChangeGate gate;
    return KmtGammaWrite(gate, "D3DKMTSetGammaRamp", g_originalKmtSetGammaRamp, args);
}

LONG APIENTRY DetourKmtAdjustGamma(const void* args) {
    static log_meter::ChangeGate gate;
    return KmtGammaWrite(gate, "D3DKMTAdjustFullscreenGamma", g_originalKmtAdjustGamma, args);
}

void PublishTrampoline(void* trampoline, void* context) {
    InterlockedExchangePointer(static_cast<void* volatile*>(context), trampoline);
}

struct Route {
    const char* name;
    void* detour;
    void* volatile* original;
    CalibrationRouteKind kind;
    uint32_t failedAttempts = 0;  // hook thread only
};

Route g_routes[] = {
    {"SetDeviceGammaRamp", reinterpret_cast<void*>(&DetourSetDeviceGammaRamp), &g_originalSetDeviceGammaRamp,
     CalibrationRouteKind::kSetDeviceGammaRamp},
    {"D3DKMTSetGammaRamp", reinterpret_cast<void*>(&DetourKmtSetGammaRamp), &g_originalKmtSetGammaRamp,
     CalibrationRouteKind::kD3DKMTSetGammaRamp},
    {"D3DKMTAdjustFullscreenGamma", reinterpret_cast<void*>(&DetourKmtAdjustGamma), &g_originalKmtAdjustGamma,
     CalibrationRouteKind::kD3DKMTAdjustFullscreenGamma},
};
CalibrationRouteRetry<std::size(g_routes)> g_routeRetry;  // hook thread only

void Install() {
    const HMODULE gdi32 = GetModuleHandleA("gdi32.dll");
    if (!gdi32) {
        return;  // asked again on the next pass
    }

    void* trampolines[std::size(g_routes)] = {};
    InlineHook::PublishedHookSpec hooks[std::size(g_routes)];
    size_t count = 0;
    size_t routeOf[std::size(g_routes)] = {};
    const bool skipD3DKMT = ce::hook_diag_isolate::SkipOpenGLHooks();
    for (size_t i = 0; i < std::size(g_routes); ++i) {
        Route& route = g_routes[i];
        if (!g_routeRetry.ShouldAttempt(i)) {
            continue;
        }
        if (!IsCalibrationRouteAllowed(route.kind, skipD3DKMT)) {
            g_routeRetry.MarkUnavailable(i);
            continue;
        }
        void* target = reinterpret_cast<void*>(GetProcAddress(gdi32, route.name));
        if (!target) {
            g_routeRetry.MarkUnavailable(i);
            HookLogImportant("ColorCalibration: gdi32.dll has no %s; that route is not guarded", route.name);
            continue;
        }
        hooks[count].target = target;
        hooks[count].detour = route.detour;
        hooks[count].outTrampoline = &trampolines[count];
        hooks[count].publisher = &PublishTrampoline;
        hooks[count].publisherContext = const_cast<void**>(route.original);
        routeOf[count] = i;
        ++count;
    }
    if (count == 0) {
        return;
    }
    InlineHook::InstallPublishedBatch(hooks, count);
    for (size_t i = 0; i < count; ++i) {
        Route& route = g_routes[routeOf[i]];
        if (hooks[i].installed) {
            g_routeRetry.MarkInstalled(routeOf[i]);
            route.failedAttempts = 0;
        } else {
            ++route.failedAttempts;
        }
        if (hooks[i].installed || log_meter::ShouldLogCadence(route.failedAttempts, 3, 300)) {
            HookLogImportant("ColorCalibration: %s %s", route.name,
                             hooks[i].installed ? "guarded" : "could NOT be hooked yet; retrying");
        }
    }
}

}  // namespace

void Service() {
    // The process-local config is resolved for this executable, unlike the host's one active
    // profile publication. Latch it so another game's target change cannot alter this process.
    if (g_LocalConfigLoaded.load(std::memory_order_acquire) && g_pLocalConfig) {
        const bool localKeep = g_pLocalConfig->graphics.keepColorCalibration;
        if (g_setting.ResolveLocalProfile(localKeep)) {
            HookLogImportant("ColorCalibration: keep_color_calibration=%s", localKeep ? "on" : "off");
        }
    }
    if (g_setting.keep() && g_routeRetry.NeedsAttempt()) {
        Install();
    }
}

}  // namespace ce::color_calibration_guard
