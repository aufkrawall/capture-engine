#include "hook/overrides/color_calibration_guard.h"

#include <windows.h>

#include <atomic>
#include <iterator>

#include "common/logging/log_meter.h"
#include "hook/hooking/inline_hook.h"
#include "hook/runtime/hook_common.h"

namespace ce::color_calibration_guard {
namespace {

using SetDeviceGammaRamp_t = BOOL(WINAPI*)(HDC, LPVOID);
// Both D3DKMT calls take one pointer to a structure CE never changes and return an NTSTATUS.
using D3DKMTGamma_t = LONG(APIENTRY*)(const void*);

constexpr LONG kStatusSuccess = 0;
constexpr LONG kStatusUnsuccessful = static_cast<LONG>(0xC0000001L);

std::atomic<bool> g_keepCalibration{false};
bool g_installAttempted = false;  // hook thread only

void* volatile g_originalSetDeviceGammaRamp = nullptr;
void* volatile g_originalKmtSetGammaRamp = nullptr;
void* volatile g_originalKmtAdjustGamma = nullptr;

bool ShouldBlock() {
    return g_keepCalibration.load(std::memory_order_acquire) && !HookIsShuttingDown();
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

void Install() {
    const HMODULE gdi32 = GetModuleHandleA("gdi32.dll");
    if (!gdi32) {
        return;  // asked again on the next pass
    }
    g_installAttempted = true;

    struct Route {
        const char* name;
        void* detour;
        void* volatile* original;
    };
    const Route routes[] = {
        {"SetDeviceGammaRamp", reinterpret_cast<void*>(&DetourSetDeviceGammaRamp), &g_originalSetDeviceGammaRamp},
        {"D3DKMTSetGammaRamp", reinterpret_cast<void*>(&DetourKmtSetGammaRamp), &g_originalKmtSetGammaRamp},
        {"D3DKMTAdjustFullscreenGamma", reinterpret_cast<void*>(&DetourKmtAdjustGamma), &g_originalKmtAdjustGamma},
    };
    void* trampolines[std::size(routes)] = {};
    InlineHook::PublishedHookSpec hooks[std::size(routes)];
    size_t count = 0;
    size_t routeOf[std::size(routes)] = {};
    for (size_t i = 0; i < std::size(routes); ++i) {
        void* target = reinterpret_cast<void*>(GetProcAddress(gdi32, routes[i].name));
        if (!target) {
            HookLogImportant("ColorCalibration: gdi32.dll has no %s; that route is not guarded", routes[i].name);
            continue;
        }
        hooks[count].target = target;
        hooks[count].detour = routes[i].detour;
        hooks[count].outTrampoline = &trampolines[count];
        hooks[count].publisher = &PublishTrampoline;
        hooks[count].publisherContext = const_cast<void**>(routes[i].original);
        routeOf[count] = i;
        ++count;
    }
    InlineHook::InstallPublishedBatch(hooks, count);
    for (size_t i = 0; i < count; ++i) {
        HookLogImportant("ColorCalibration: %s %s", routes[routeOf[i]].name,
                         hooks[i].installed ? "guarded" : "could NOT be hooked; that route is not guarded");
    }
}

}  // namespace

void Service() {
    // A host that went away leaves the last published choice; HookIsShuttingDown covers a dormant hook.
    if (const SharedMemoryLayout* shared = GetHookSharedMemory()) {
        const bool keep = shared->graphicsConfig.keepColorCalibration;
        if (g_keepCalibration.exchange(keep, std::memory_order_acq_rel) != keep) {
            HookLogImportant("ColorCalibration: keep_color_calibration=%s", keep ? "on" : "off");
        }
    }
    if (!g_installAttempted && g_keepCalibration.load(std::memory_order_acquire)) {
        Install();
    }
}

}  // namespace ce::color_calibration_guard
