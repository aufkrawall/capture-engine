#include "hotkey_input_hook.h"
#include "common/platform/thread_label.h"

#include <atomic>

#include <cstring>
#include <thread>

#include "common/crash/crash_handler.h"

#include "common/overlay/hotkey_matcher.h"

#include "common/overlay/keyboard_hook_policy.h"

#include "common/logging/logging.h"

namespace {

namespace policy = ce::keyboard_hook;

// Thread messages the hook thread handles itself.
constexpr UINT kMsgRearmHook = WM_APP + 1;
constexpr UINT kMsgReleaseHookForCrash = WM_APP + 2;

struct HotkeyHookState {
    SRWLOCK bindingsLock = SRWLOCK_INIT;
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    size_t bindingCount = 0;

    // Touched only by the hook thread.
    HotkeyMatcher matcher;
    HotkeyModifierTracker modifiers;

    // The live hook. Whoever removes it exchanges it out first, so the hook
    // thread and the crash path can never both unhook the same handle.
    std::atomic<HHOOK> hook{nullptr};
    std::atomic<DWORD> timeoutMs{policy::kDefaultLowLevelHooksTimeoutMs};
    std::atomic<DWORD> installError{0};
    std::atomic<bool> timeCritical{false};
    std::atomic<bool> rearmPending{false};
    std::atomic<bool> crashReleased{false};
    HANDLE crashReleasedEvent = nullptr;

    // Published before the hook thread starts, immutable until after it joins.
    HotkeyDeliveryTarget deliveryTarget;
    std::atomic<DWORD> hookThreadId{0};
    std::atomic<bool> installed{false};
    std::thread thread;

    // Diagnostics. The hook thread only counts; the controller thread logs,
    // because a log write can block on the file system and the hook thread
    // must never block.
    std::atomic<uint64_t> delivered{0};
    std::atomic<uint64_t> deliveryFailures{0};
    std::atomic<DWORD> lastDeliveryError{0};
    std::atomic<uint64_t> lateCallbacks{0};
    std::atomic<uint64_t> pastTimeoutCallbacks{0};
    std::atomic<DWORD> worstCallbackAgeMs{0};
    std::atomic<uint64_t> rearms{0};
    std::atomic<uint64_t> rearmFailures{0};
    std::atomic<DWORD> lastRearmError{0};
    std::atomic<uint64_t> systemRemovals{0};
};

HotkeyHookState g_HotkeyHook;

// ---- API 2.3 hotkey capture ------------------------------------------------------------
// The capture is a mode of the hook above and not a second hook: the same callback consumes its
// keys, which is why the two can never both answer one press. No GetTickCount64 reading reaches
// this sentinel, so it can only mean "an end is being published right now".
constexpr uint64_t kCaptureEnding = 0xFFFFFFFFFFFFFFFFull;

struct HotkeyCaptureState {
    // The capture's whole gate in one word: 0 = no capture, kCaptureEnding = an end is being
    // published right now, otherwise the GetTickCount64 deadline of the armed capture. One word,
    // because a key event must never see a capture armed with the previous capture's deadline, and
    // because ending it - from the hook, from a cancel, from the timeout - has to have exactly one
    // winner.
    std::atomic<uint64_t> deadlineMs{0};
    // The end the engine has not taken yet, as HotkeyCaptureEnd + 1; 0 = nothing waiting.
    std::atomic<int32_t> end{0};
    std::atomic<int32_t> endVkey{0};
    std::atomic<uint32_t> endModifiers{0};
    std::atomic<HANDLE> wake{nullptr};
    // Hook thread only. The keys whose press a capture consumed, so their release is consumed with it: this table is
    // what answers both directions of a keystroke. An entry leaves it with the release it belongs to, and the end of a
    // capture drops the ones whose key is up again. sawArmed tells whether the capture that ran already saw a key.
    bool consumedDown[256] = {};
    bool sawArmed = false;
};

HotkeyCaptureState g_HotkeyCapture;

uint32_t ModifierBits(const HotkeyModifierState& modifiers) {
    return (modifiers.ctrl ? 1u : 0u) | (modifiers.shift ? 2u : 0u) | (modifiers.alt ? 4u : 0u) |
           (modifiers.win ? 8u : 0u);
}

HotkeyModifierState ModifiersFromBits(uint32_t bits) {
    HotkeyModifierState modifiers;
    modifiers.ctrl = (bits & 1u) != 0;
    modifiers.shift = (bits & 2u) != 0;
    modifiers.alt = (bits & 4u) != 0;
    modifiers.win = (bits & 8u) != 0;
    return modifiers;
}

bool CaptureArmed(const uint64_t deadline) {
    return deadline != 0 && deadline != kCaptureEnding;
}

// Ends the capture unless something already ended it: true for the one caller that did. The
// deadline word is what arbitrates, so a chord, an Esc, a cancel and the timeout can never produce
// two ends for one begin.
bool PublishHotkeyCaptureEnd(HotkeyCaptureEnd end, int vkey, const HotkeyModifierState& modifiers) {
    uint64_t armed = g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire);
    if (!CaptureArmed(armed))
        return false;
    if (!g_HotkeyCapture.deadlineMs.compare_exchange_strong(armed, kCaptureEnding, std::memory_order_acq_rel))
        return false;
    // The fields are written before the end is published, and the gate stays shut until they are,
    // so a begin can never slip in and take this end for its own capture.
    g_HotkeyCapture.endVkey.store(vkey, std::memory_order_relaxed);
    g_HotkeyCapture.endModifiers.store(ModifierBits(modifiers), std::memory_order_relaxed);
    g_HotkeyCapture.end.store(static_cast<int32_t>(end) + 1, std::memory_order_release);
    g_HotkeyCapture.deadlineMs.store(0, std::memory_order_release);
    if (const HANDLE wake = g_HotkeyCapture.wake.load(std::memory_order_acquire))
        SetEvent(wake);
    return true;
}

// The key a chord's virtual key is spelled as in [Hotkeys], word for word as ParseHotkey reads it.
// A letter or a digit is its own character, so `letter` holds that. Null for a key the loader has
// no word for.
const char* HotkeyKeyText(int vkey, char* letter) {
    if ((vkey >= '0' && vkey <= '9') || (vkey >= 'A' && vkey <= 'Z')) {
        letter[0] = static_cast<char>(vkey);
        letter[1] = '\0';
        return letter;
    }
    static const char* const kFunctionKeys[24] = {"F1",  "F2",  "F3",  "F4",  "F5",  "F6",  "F7",  "F8",
                                                  "F9",  "F10", "F11", "F12", "F13", "F14", "F15", "F16",
                                                  "F17", "F18", "F19", "F20", "F21", "F22", "F23", "F24"};
    if (vkey >= VK_F1 && vkey <= VK_F24)
        return kFunctionKeys[vkey - VK_F1];
    // Every named key [Hotkeys] knows, spelled as ParseHotkey reads it back. A table rather than a
    // switch because it is a lookup, not a decision.
    struct NamedKey {
        int vkey;
        const char* text;
    };
    static constexpr NamedKey kNamedKeys[] = {
        {VK_SPACE, "SPACE"},
        {VK_RETURN, "ENTER"},
        {VK_ESCAPE, "ESC"},
        {VK_TAB, "TAB"},
        {VK_BACK, "BACKSPACE"},
        {VK_DELETE, "DELETE"},
        {VK_INSERT, "INSERT"},
        {VK_HOME, "HOME"},
        {VK_END, "END"},
        {VK_PRIOR, "PAGEUP"},
        {VK_NEXT, "PAGEDOWN"},
        {VK_UP, "UP"},
        {VK_DOWN, "DOWN"},
        {VK_LEFT, "LEFT"},
        {VK_RIGHT, "RIGHT"},
        {VK_SNAPSHOT, "PRINTSCREEN"},
        {VK_SCROLL, "SCROLLLOCK"},
        {VK_PAUSE, "PAUSE"},
        {VK_NUMPAD0, "NUMPAD0"},
        {VK_NUMPAD1, "NUMPAD1"},
        {VK_NUMPAD2, "NUMPAD2"},
        {VK_NUMPAD3, "NUMPAD3"},
        {VK_NUMPAD4, "NUMPAD4"},
        {VK_NUMPAD5, "NUMPAD5"},
        {VK_NUMPAD6, "NUMPAD6"},
        {VK_NUMPAD7, "NUMPAD7"},
        {VK_NUMPAD8, "NUMPAD8"},
        {VK_NUMPAD9, "NUMPAD9"},
        {VK_MULTIPLY, "MULTIPLY"},
        {VK_ADD, "ADD"},
        {VK_SUBTRACT, "SUBTRACT"},
        {VK_DECIMAL, "DECIMAL"},
        {VK_DIVIDE, "DIVIDE"},
        {VK_OEM_MINUS, "MINUS"},
        {VK_OEM_PLUS, "PLUS"},
    };
    for (const NamedKey& named : kNamedKeys) {
        if (named.vkey == vkey)
            return named.text;
    }
    return nullptr;
}

bool AppendComboText(char* buffer, size_t capacity, size_t& length, const char* text) {
    const size_t added = std::strlen(text);
    if (length + added + 1 > capacity)
        return false;
    std::memcpy(buffer + length, text, added);
    length += added;
    buffer[length] = '\0';
    return true;
}

void RememberConsumedKey(int vkey) {
    if (vkey >= 0 && vkey < 256)
        g_HotkeyCapture.consumedDown[vkey] = true;
}

bool ReleaseConsumedKey(int vkey) {
    if (vkey < 0 || vkey >= 256 || !g_HotkeyCapture.consumedDown[vkey])
        return false;
    g_HotkeyCapture.consumedDown[vkey] = false;
    return true;
}

// Drops the releases a capture still owns for keys that are up again: their press was consumed but the release never
// reached this hook, so such an entry could only swallow the release of an unrelated later press. A key that is still
// down keeps its entry, because its release must still be consumed with the press it belongs to. `pressed` is the key
// this event just took down and is always kept: the asynchronous key state can lag the hook callback that consumed it.
void PruneConsumedKeys(int pressed) {
    for (int vkey = 0; vkey < 256; ++vkey) {
        if (vkey == pressed || !g_HotkeyCapture.consumedDown[vkey])
            continue;
        if ((GetAsyncKeyState(vkey) & 0x8000) == 0)
            g_HotkeyCapture.consumedDown[vkey] = false;
    }
}

// The capture state that belongs to the hook thread: the armed deadline and the releases a capture still owes. A
// published end is not part of it, because a begin the engine accepted may still be owed that end.
void ClearHotkeyCaptureInput() {
    g_HotkeyCapture.deadlineMs.store(0, std::memory_order_release);
    std::memset(g_HotkeyCapture.consumedDown, 0, sizeof(g_HotkeyCapture.consumedDown));
    g_HotkeyCapture.sawArmed = false;
}

DWORD ReadLowLevelHooksTimeoutMs() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"LowLevelHooksTimeout", RRF_RT_REG_DWORD,
                     nullptr, &value, &size) == ERROR_SUCCESS) {
        return policy::ResolveLowLevelHooksTimeoutMs(true, value);
    }
    wchar_t text[16] = {};
    size = sizeof(text);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"LowLevelHooksTimeout", RRF_RT_REG_SZ, nullptr,
                     text, &size) == ERROR_SUCCESS) {
        wchar_t* end = nullptr;
        const unsigned long parsed = wcstoul(text, &end, 10);
        if (end != text)
            return policy::ResolveLowLevelHooksTimeoutMs(true, static_cast<DWORD>(parsed));
    }
    return policy::ResolveLowLevelHooksTimeoutMs(false, 0);
}

void RecordWorstCallbackAge(DWORD ageMs) {
    DWORD worst = g_HotkeyHook.worstCallbackAgeMs.load(std::memory_order_relaxed);
    while (ageMs > worst &&
           !g_HotkeyHook.worstCallbackAgeMs.compare_exchange_weak(worst, ageMs, std::memory_order_relaxed)) {
    }
}

bool HandleKeyEvent(WPARAM message, const KBDLLHOOKSTRUCT& event, bool pastTimeout) {
    HotkeyKeyAction action;
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        action = HotkeyKeyAction::KeyDown;
    } else if (message == WM_KEYUP || message == WM_SYSKEYUP) {
        action = HotkeyKeyAction::KeyUp;
    } else {
        return false;
    }

    const int vkey = static_cast<int>(event.vkCode);
    // The callback runs before Windows updates the asynchronous key state, and a key the capture
    // consumes never updates it. The held modifiers therefore come from the events this hook has
    // observed, not from GetAsyncKeyState.
    g_HotkeyHook.modifiers.Observe(action, vkey);
    const HotkeyModifierState modifiers = g_HotkeyHook.modifiers.State();

    // The capture owns every key press while it runs, and a release only when it consumed that press. Consulting it
    // before the binding table and before the matcher is what keeps a chord out of the configured hotkeys, the
    // WM_HOTKEY path and the foreground application: a key the capture consumes reaches none of them. An event the
    // system already passed on cannot be taken back, so it only feeds the capture's own decision - and the capture is
    // given that same verdict, because it must neither consume nor book an event the application already has.
    const HotkeyCaptureKey capture = ObserveHotkeyCaptureKey(action, vkey, modifiers, GetTickCount64(), pastTimeout);
    if (capture.resetMatcher) {
        // No key the capture consumed reached the matcher, so its key state cannot be trusted: a
        // key held when the capture began and released during it was never seen, and the next press
        // would look like auto-repeat. It starts over, exactly as after a re-installed hook.
        g_HotkeyHook.matcher.Reset();
    }
    if (capture.consume)
        return !pastTimeout;

    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    size_t count = 0;
    // Never wait here. A low-level keyboard hook that blocks stalls the input of
    // every process on the desktop, and the system drops hooks that answer too
    // slowly. A press that lands exactly while the table is being republished is
    // simply not matched here and stays with the RegisterHotKey path; the key
    // bookkeeping below still runs, so no later press is misread as a repeat.
    // An event the system already passed on is only bookkept for the same
    // reason: the application has it, so it can neither be consumed nor acted on.
    if (!pastTimeout && TryAcquireSRWLockShared(&g_HotkeyHook.bindingsLock)) {
        count = g_HotkeyHook.bindingCount;
        for (size_t i = 0; i < count && i < kMaxHotkeyBindings; ++i)
            bindings[i] = g_HotkeyHook.bindings[i];
        ReleaseSRWLockShared(&g_HotkeyHook.bindingsLock);
    }

    const HotkeyMatchResult match = g_HotkeyHook.matcher.Observe(bindings, count, vkey, action, modifiers);
    if (pastTimeout)
        return false;
    if (match.id == 0)
        return match.swallow;

    if (!g_HotkeyHook.deliveryTarget.Post(match.id, vkey)) {
        // The press could not be acted on, so it must not be eaten either.
        g_HotkeyHook.matcher.ClearSwallow(vkey);
        g_HotkeyHook.lastDeliveryError.store(GetLastError(), std::memory_order_relaxed);
        g_HotkeyHook.deliveryFailures.fetch_add(1, std::memory_order_release);
        return false;
    }

    g_HotkeyHook.delivered.fetch_add(1, std::memory_order_relaxed);
    return true;
}

LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam != 0) {
        const auto& event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const DWORD timeoutMs = g_HotkeyHook.timeoutMs.load(std::memory_order_relaxed);
        const DWORD ageMs = policy::CallbackAgeMs(event.time, GetTickCount());
        const bool injected = (event.flags & LLKHF_INJECTED) != 0;
        const bool pastTimeout = !injected && policy::IsPastSystemTimeout(ageMs, timeoutMs);
        if (policy::ShouldRearmAfterCallback(ageMs, timeoutMs, injected)) {
            // This thread was held long enough for the system to count, or to
            // be about to count, a timeout against the hook. Re-arm once the
            // queued callbacks are drained; posted messages run after them.
            RecordWorstCallbackAge(ageMs);
            g_HotkeyHook.lateCallbacks.fetch_add(1, std::memory_order_relaxed);
            if (pastTimeout)
                g_HotkeyHook.pastTimeoutCallbacks.fetch_add(1, std::memory_order_relaxed);
            if (!g_HotkeyHook.rearmPending.exchange(true, std::memory_order_acq_rel))
                PostThreadMessage(GetCurrentThreadId(), kMsgRearmHook, 0, 0);
        }
        // Consuming the key is what makes the two delivery paths mutually
        // exclusive: a key the hook eats never reaches hotkey processing, so it
        // can never also arrive as WM_HOTKEY.
        if (HandleKeyEvent(wParam, event, pastTimeout))
            return 1;
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

// SetWindowsHookEx documents hMod as the module that contains the hook procedure, and that is what
// this returns: the executable while the runtime is linked into it, the library once it lives in a
// DLL. A low-level hook is never injected into other processes (the system calls it back on the
// installing thread), and Windows 11 build 26300 was observed to install it and deliver callbacks
// with NULL, an unrelated module or the executable's handle for a DLL-resident procedure. Passing
// the owner is the documented contract anyway, so it holds on versions that validate hMod.
HMODULE ProcedureModule() {
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&LowLevelKeyboardProc), &module))
        return module;
    return GetModuleHandleW(nullptr);
}

// Swaps in a fresh hook. The system counts timeouts per hook and removes one
// after repeated timeouts without telling its owner, so after any late answer
// the hook is replaced: the new one starts with a clean history, and failing to
// remove the old one proves the system had already taken it away. The new hook
// is installed before the old one is removed, so no keystroke goes unobserved.
void RearmHook() {
    g_HotkeyHook.rearmPending.store(false, std::memory_order_release);
    if (g_HotkeyHook.crashReleased.load(std::memory_order_acquire))
        return;
    const HHOOK fresh = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, ProcedureModule(), 0);
    if (!fresh) {
        g_HotkeyHook.lastRearmError.store(GetLastError(), std::memory_order_relaxed);
        g_HotkeyHook.rearmFailures.fetch_add(1, std::memory_order_release);
        return;
    }
    const HHOOK previous = g_HotkeyHook.hook.exchange(fresh, std::memory_order_acq_rel);
    if (previous && !UnhookWindowsHookEx(previous))
        g_HotkeyHook.systemRemovals.fetch_add(1, std::memory_order_relaxed);
    g_HotkeyHook.rearms.fetch_add(1, std::memory_order_release);
    // The crash path may have run between the check above and the exchange.
    if (g_HotkeyHook.crashReleased.load(std::memory_order_acquire)) {
        if (const HHOOK stray = g_HotkeyHook.hook.exchange(nullptr, std::memory_order_acq_rel))
            UnhookWindowsHookEx(stray);
    }
}

void HotkeyHookThreadMain(HANDLE readyEvent) {
    ce::platform::NameCurrentThread("CE hotkey hook");
    // Give the thread a message queue before anyone can post to it.
    MSG msg;
    PeekMessage(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    g_HotkeyHook.hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    // Every keystroke on the desktop waits for this thread, and it does only a
    // few microseconds of work per event, so it runs at the highest priority
    // of its class: a game's busy render threads must not be able to queue it.
    g_HotkeyHook.timeCritical.store(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL) != FALSE,
                                    std::memory_order_relaxed);
    g_HotkeyHook.timeoutMs.store(ReadLowLevelHooksTimeoutMs(), std::memory_order_relaxed);

    g_HotkeyHook.matcher.Reset();
    const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, ProcedureModule(), 0);
    g_HotkeyHook.installError.store(hook ? 0 : GetLastError(), std::memory_order_relaxed);
    g_HotkeyHook.hook.store(hook, std::memory_order_release);
    g_HotkeyHook.installed.store(hook != nullptr, std::memory_order_release);
    // Seed after the hook is installed and before this thread pumps: a key held when the hook starts is already in
    // this state, and every event from here on updates it in the callback.
    if (hook)
        g_HotkeyHook.modifiers = HotkeyModifierTracker::FromSystem();
    SetEvent(readyEvent);
    if (!hook)
        return;

    // No logging on this thread while the hook is installed: see HotkeyHookState.
    while (true) {
        const BOOL result = GetMessage(&msg, nullptr, 0, 0);
        if (result == 0 || result == -1)
            break;
        if (msg.hwnd == nullptr && msg.message == kMsgRearmHook) {
            RearmHook();
            continue;
        }
        if (msg.hwnd == nullptr && msg.message == kMsgReleaseHookForCrash) {
            if (const HHOOK current = g_HotkeyHook.hook.exchange(nullptr, std::memory_order_acq_rel))
                UnhookWindowsHookEx(current);
            if (g_HotkeyHook.crashReleasedEvent)
                SetEvent(g_HotkeyHook.crashReleasedEvent);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    if (const HHOOK current = g_HotkeyHook.hook.exchange(nullptr, std::memory_order_acq_rel))
        UnhookWindowsHookEx(current);
    g_HotkeyHook.installed.store(false, std::memory_order_release);
    LogInfo("[Hotkey] Keyboard hook removed (deliveries=%llu rearms=%llu systemRemovals=%llu)",
            (unsigned long long)g_HotkeyHook.delivered.load(std::memory_order_relaxed),
            (unsigned long long)g_HotkeyHook.rearms.load(std::memory_order_relaxed),
            (unsigned long long)g_HotkeyHook.systemRemovals.load(std::memory_order_relaxed));
}

// Crash-path release. Runs on the crashing thread before the dump suspends the
// process: removing the hook from here is immediate when the system allows it
// from this thread; otherwise the hook thread removes it, bounded by the system
// timeout because waiting longer than the system itself would is pointless.
void ReleaseHotkeyInputHookForCrash() {
    g_HotkeyHook.crashReleased.store(true, std::memory_order_release);
    const HHOOK hook = g_HotkeyHook.hook.exchange(nullptr, std::memory_order_acq_rel);
    if (!hook || UnhookWindowsHookEx(hook))
        return;
    // The handle is out of the slot; hand it back so the hook thread can remove it.
    g_HotkeyHook.hook.store(hook, std::memory_order_release);
    const DWORD hookThreadId = g_HotkeyHook.hookThreadId.load(std::memory_order_acquire);
    if (hookThreadId == 0 || hookThreadId == GetCurrentThreadId() || !g_HotkeyHook.crashReleasedEvent)
        return;
    if (PostThreadMessage(hookThreadId, kMsgReleaseHookForCrash, 0, 0))
        WaitForSingleObject(g_HotkeyHook.crashReleasedEvent, g_HotkeyHook.timeoutMs.load(std::memory_order_relaxed));
}

struct HotkeyHookReport {
    uint64_t deliveryFailures = 0;
    uint64_t lateCallbacks = 0;
    uint64_t pastTimeoutCallbacks = 0;
    uint64_t rearms = 0;
    uint64_t rearmFailures = 0;
    uint64_t systemRemovals = 0;
};

HotkeyHookReport g_LastHotkeyHookReport;  // controller thread only

}  // namespace

bool RegisterConfiguredHotkey(int hotkeyId, const AppConfig::HotkeyConfig& hotkey, const char* name) {
    if (hotkey.vkey == 0)
        return false;
    if (RegisterHotKey(NULL, hotkeyId, hotkey.GetModifiers(), hotkey.vkey))
        return true;
    LogError(
        "[Hotkey] Failed to register the %s hotkey vk=0x%02X (error %lu); another application owns this combination, "
        "so CaptureEngine leaves it to that application",
        name, hotkey.vkey, GetLastError());
    return false;
}

void PublishHotkeyBindings(const AppConfig& config, const HotkeyOwnership& ownership) {
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, ownership, bindings, kMaxHotkeyBindings);

    AcquireSRWLockExclusive(&g_HotkeyHook.bindingsLock);
    for (size_t i = 0; i < kMaxHotkeyBindings; ++i)
        g_HotkeyHook.bindings[i] = bindings[i];
    g_HotkeyHook.bindingCount = count;
    ReleaseSRWLockExclusive(&g_HotkeyHook.bindingsLock);

    for (size_t i = 0; i < count; ++i) {
        LogDebug("[Hotkey] Binding id=%d vk=0x%02X ctrl=%d shift=%d alt=%d win=%d", bindings[i].id, bindings[i].vkey,
                 bindings[i].ctrl ? 1 : 0, bindings[i].shift ? 1 : 0, bindings[i].alt ? 1 : 0,
                 bindings[i].win ? 1 : 0);
    }
}

bool StartHotkeyInputHook(HotkeyDeliveryTarget target) {
    if (!target.IsValid()) {
        LogError("[Hotkey] Refusing to start the keyboard hook without a valid delivery target");
        return false;
    }
    if (g_HotkeyHook.thread.joinable()) {
        if (g_HotkeyHook.deliveryTarget != target) {
            LogError("[Hotkey] Refusing to retarget the active keyboard hook; stop it first");
            return false;
        }
        return g_HotkeyHook.installed.load(std::memory_order_acquire);
    }

    HANDLE readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readyEvent) {
        LogError("[Hotkey] Failed to create the keyboard hook startup event (error %lu)", GetLastError());
        return false;
    }
    if (!g_HotkeyHook.crashReleasedEvent)
        g_HotkeyHook.crashReleasedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_HotkeyHook.crashReleased.store(false, std::memory_order_release);

    g_HotkeyHook.deliveryTarget = target;
    g_HotkeyHook.thread = std::thread(HotkeyHookThreadMain, readyEvent);
    WaitForSingleObject(readyEvent, INFINITE);
    CloseHandle(readyEvent);

    const bool installed = g_HotkeyHook.installed.load(std::memory_order_acquire);
    if (!installed) {
        LogError(
            "[Hotkey] Keyboard hook could not be installed (error %lu); hotkeys depend on RegisterHotKey alone and "
            "stay unavailable in applications that register RIDEV_NOHOTKEYS",
            g_HotkeyHook.installError.load(std::memory_order_relaxed));
        StopHotkeyInputHook();
        return false;
    }
    RegisterCrashPreDumpCallback(ReleaseHotkeyInputHookForCrash);
    LogInfo(
        "[Hotkey] Keyboard hook installed; hotkeys also reach applications that suppress them "
        "(systemTimeout=%lu ms, timeCritical=%d)",
        g_HotkeyHook.timeoutMs.load(std::memory_order_relaxed),
        g_HotkeyHook.timeCritical.load(std::memory_order_relaxed) ? 1 : 0);
    return true;
}

void StopHotkeyInputHook() {
    if (!g_HotkeyHook.thread.joinable()) {
        // No hook thread is left that could publish or consume anything, so a capture from an
        // earlier session is ended here rather than leaving the next one busy. An end that was already published
        // stays: it is the answer to a begin the engine accepted, and only the engine may drop it.
        ClearHotkeyCaptureInput();
        return;
    }
    UnregisterCrashPreDumpCallback(ReleaseHotkeyInputHookForCrash);
    const DWORD hookThreadId = g_HotkeyHook.hookThreadId.load(std::memory_order_acquire);
    if (hookThreadId != 0)
        PostThreadMessage(hookThreadId, WM_QUIT, 0, 0);
    g_HotkeyHook.thread.join();
    g_HotkeyHook.hookThreadId.store(0, std::memory_order_release);
    g_HotkeyHook.deliveryTarget = {};
    // The hook thread is joined, so the keys a capture still owned can never be released. An end it published before
    // the join stays for the engine to take: a chord recorded a moment before a shutdown must reach the client as that
    // chord, not as the cancel a stopped hook would otherwise produce.
    ClearHotkeyCaptureInput();
    ReportHotkeyInputHookDiagnostics();
}

HMODULE HotkeyInputHookModule() {
    return ProcedureModule();
}

bool IsHotkeyInputHookActive() {
    return g_HotkeyHook.installed.load(std::memory_order_acquire);
}

uint64_t GetHotkeyInputHookDeliveredCount() {
    return g_HotkeyHook.delivered.load(std::memory_order_relaxed);
}

void ReportHotkeyInputHookDiagnostics() {
    HotkeyHookReport now;
    now.deliveryFailures = g_HotkeyHook.deliveryFailures.load(std::memory_order_acquire);
    now.lateCallbacks = g_HotkeyHook.lateCallbacks.load(std::memory_order_relaxed);
    now.pastTimeoutCallbacks = g_HotkeyHook.pastTimeoutCallbacks.load(std::memory_order_relaxed);
    now.rearms = g_HotkeyHook.rearms.load(std::memory_order_acquire);
    now.rearmFailures = g_HotkeyHook.rearmFailures.load(std::memory_order_acquire);
    now.systemRemovals = g_HotkeyHook.systemRemovals.load(std::memory_order_relaxed);
    HotkeyHookReport& last = g_LastHotkeyHookReport;

    if (now.deliveryFailures != last.deliveryFailures) {
        LogError("[Hotkey] %llu keyboard-hook hotkey press(es) could not be delivered (error %lu); those keys passed "
                 "through (total=%llu)",
                 (unsigned long long)(now.deliveryFailures - last.deliveryFailures),
                 g_HotkeyHook.lastDeliveryError.load(std::memory_order_relaxed),
                 (unsigned long long)now.deliveryFailures);
    }
    if (now.lateCallbacks != last.lateCallbacks) {
        // Every late answer held keyboard input for the whole desktop.
        LogWarn("[Hotkey] Keyboard hook answered late %llu time(s), %llu past the system timeout (worst %lu ms, "
                "systemTimeout=%lu ms); desktop input waited on CaptureEngine",
                (unsigned long long)(now.lateCallbacks - last.lateCallbacks),
                (unsigned long long)(now.pastTimeoutCallbacks - last.pastTimeoutCallbacks),
                g_HotkeyHook.worstCallbackAgeMs.exchange(0, std::memory_order_relaxed),
                g_HotkeyHook.timeoutMs.load(std::memory_order_relaxed));
    }
    if (now.rearms != last.rearms || now.systemRemovals != last.systemRemovals) {
        LogInfo("[Hotkey] Keyboard hook re-armed %llu time(s) (total=%llu)",
                (unsigned long long)(now.rearms - last.rearms), (unsigned long long)now.rearms);
        if (now.systemRemovals != last.systemRemovals) {
            LogError("[Hotkey] Windows had already removed the keyboard hook after repeated timeouts; the re-arm "
                     "restored it (systemRemovals=%llu)",
                     (unsigned long long)now.systemRemovals);
        }
    }
    if (now.rearmFailures != last.rearmFailures) {
        LogError("[Hotkey] Keyboard hook could not be re-armed (error %lu, failures=%llu); hotkeys may depend on "
                 "RegisterHotKey alone",
                 g_HotkeyHook.lastRearmError.load(std::memory_order_relaxed), (unsigned long long)now.rearmFailures);
    }
    last = now;
}

bool IsHotkeyChordKey(int vkey) {
    char letter[2] = {};
    return HotkeyKeyText(vkey, letter) != nullptr;
}

size_t WriteHotkeyComboText(char* buffer, size_t capacity, int vkey, const HotkeyModifierState& modifiers) {
    if (!buffer || capacity == 0)
        return 0;
    buffer[0] = '\0';
    char letter[2] = {};
    const char* const key = HotkeyKeyText(vkey, letter);
    if (!key)
        return 0;
    // The modifiers in one fixed order and then the key: exactly one spelling per chord, so a
    // capture's answer can be compared as text and written into [Hotkeys] unchanged.
    struct Prefix {
        bool set;
        const char* text;
    };
    const Prefix prefixes[] = {
        {modifiers.ctrl, "CTRL+"}, {modifiers.shift, "SHIFT+"}, {modifiers.alt, "ALT+"}, {modifiers.win, "WIN+"}};
    size_t length = 0;
    for (const Prefix& prefix : prefixes) {
        if (prefix.set && !AppendComboText(buffer, capacity, length, prefix.text))
            return 0;
    }
    if (!AppendComboText(buffer, capacity, length, key))
        return 0;
    return length;
}

bool BeginHotkeyCapture(uint32_t timeoutMs, uint64_t nowMs) {
    // One capture at a time, and one end at a time: an end the engine has not taken yet still
    // belongs to the begin that produced it, so a begin arriving before it was reported is busy.
    if (g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire) != 0 ||
        g_HotkeyCapture.end.load(std::memory_order_acquire) != 0)
        return false;
    const uint64_t timeout = timeoutMs == 0 ? kHotkeyCaptureTimeoutDefaultMs : timeoutMs;
    uint64_t idle = 0;
    return g_HotkeyCapture.deadlineMs.compare_exchange_strong(idle, nowMs + timeout, std::memory_order_acq_rel);
}

bool CancelHotkeyCapture() {
    return PublishHotkeyCaptureEnd(HotkeyCaptureEnd::Canceled, 0, HotkeyModifierState());
}

void DiscardHotkeyCapture() {
    ClearHotkeyCaptureInput();
    g_HotkeyCapture.endVkey.store(0, std::memory_order_relaxed);
    g_HotkeyCapture.endModifiers.store(0, std::memory_order_relaxed);
    g_HotkeyCapture.end.store(0, std::memory_order_release);
}

bool IsHotkeyCaptureArmed() {
    return CaptureArmed(g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire));
}

uint32_t HotkeyCaptureRemainingMs(uint64_t nowMs) {
    const uint64_t deadline = g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire);
    if (!CaptureArmed(deadline) || nowMs >= deadline)
        return 0;
    return static_cast<uint32_t>(deadline - nowMs);
}

void ExpireHotkeyCapture(uint64_t nowMs) {
    const uint64_t deadline = g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire);
    if (!CaptureArmed(deadline) || nowMs < deadline)
        return;
    PublishHotkeyCaptureEnd(HotkeyCaptureEnd::TimedOut, 0, HotkeyModifierState());
}

HotkeyCaptureKey ObserveHotkeyCaptureKey(HotkeyKeyAction action, int vkey, const HotkeyModifierState& modifiers,
                                         uint64_t nowMs, bool pastTimeout) {
    HotkeyCaptureKey result;
    const uint64_t deadline = g_HotkeyCapture.deadlineMs.load(std::memory_order_acquire);
    const bool armed = CaptureArmed(deadline);
    const bool live = armed && nowMs < deadline;
    if (armed && !live) {
        // The deadline passed while this key was on its way: the capture is over and the key belongs to the
        // application again. A release still answers for the press it belongs to, which the capture consumed, so the
        // same bookkeeping runs here as at the end of a capture; the engine reports the timeout from its tick as well.
        if (action == HotkeyKeyAction::KeyUp)
            result.consume = ReleaseConsumedKey(vkey);
        PublishHotkeyCaptureEnd(HotkeyCaptureEnd::TimedOut, 0, HotkeyModifierState());
    } else if (live) {
        g_HotkeyCapture.sawArmed = true;
        if (action == HotkeyKeyAction::KeyDown) {
            // A press is the capture's only when the system has not already passed it on, and that single verdict
            // decides all three consequences: it is consumed, it is remembered for its release, and it may build a
            // chord. Booking a press the application already has would withhold a release it must receive - the
            // modifier that stays down until the user taps it again - and a chord built from such a press is not the
            // keystroke the user made here. So nothing of it happens: no consume, no entry, no end.
            if (!pastTimeout) {
                result.consume = true;
                // Recorded now, so the release of this very key is consumed after the capture ended.
                RememberConsumedKey(vkey);
                HotkeyCaptureEnd end = HotkeyCaptureEnd::None;
                HotkeyModifierState chord;
                if (vkey == VK_ESCAPE) {
                    end = HotkeyCaptureEnd::Canceled;
                } else if (!IsHotkeyModifierKey(vkey) && IsHotkeyChordKey(vkey)) {
                    // A modifier is only part of the chord, and a key the [Hotkeys] parser cannot spell
                    // would produce a combination the loader refuses: the capture waits for another key.
                    end = HotkeyCaptureEnd::Captured;
                    chord = modifiers;
                }
                if (end != HotkeyCaptureEnd::None)
                    PublishHotkeyCaptureEnd(end, vkey, chord);
            }
        } else {
            // A release is consumed only when the press it belongs to was consumed, which the table answers. A key
            // that was already down when this capture armed was never the capture's: the application saw its press,
            // so its release must reach that application too, or it is left with half a keystroke.
            result.consume = ReleaseConsumedKey(vkey);
        }
    } else if (action == HotkeyKeyAction::KeyUp) {
        // The release of a press the capture consumed is consumed too, so no application sees half a keystroke.
        result.consume = ReleaseConsumedKey(vkey);
    }
    if (!IsHotkeyCaptureArmed() && g_HotkeyCapture.sawArmed) {
        // No key the capture consumed reached the matcher, so its key state cannot be trusted: a key held when the
        // capture began and released during it was never seen, and the next press would look like auto-repeat. It
        // starts over, exactly as after a re-installed hook. The releases the capture still owed for keys that are up
        // again end with it, so no entry can outlive the capture it belongs to.
        g_HotkeyCapture.sawArmed = false;
        PruneConsumedKeys(action == HotkeyKeyAction::KeyDown && result.consume ? vkey : -1);
        result.resetMatcher = true;
    }
    // Delivery is decided by that same verdict, so an entry this event cleared above - the key is up again - must not
    // turn into a consume of a key the application is already receiving.
    if (pastTimeout)
        result.consume = false;
    return result;
}

bool TakeHotkeyCaptureEnd(HotkeyCaptureEvent& out) {
    const int32_t published = g_HotkeyCapture.end.load(std::memory_order_acquire);
    if (published == 0)
        return false;
    out.end = static_cast<HotkeyCaptureEnd>(published - 1);
    out.vkey = g_HotkeyCapture.endVkey.load(std::memory_order_relaxed);
    out.modifiers = ModifiersFromBits(g_HotkeyCapture.endModifiers.load(std::memory_order_relaxed));
    g_HotkeyCapture.end.store(0, std::memory_order_release);
    return true;
}

void SetHotkeyCaptureWake(HANDLE wake) {
    g_HotkeyCapture.wake.store(wake, std::memory_order_release);
}
