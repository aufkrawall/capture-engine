#pragma once

#include <windows.h>

#include "common/config/config.h"

#include "common/overlay/hotkey_matcher.h"
#include "common/overlay/hotkey_delivery_target.h"

#include <cstddef>
#include <cstdint>

// Delivery of the configured global hotkeys for foreground applications that
// suppress application hotkeys.
//
// RegisterHotKey alone is not sufficient: a process that registers its
// raw-input keyboard with RIDEV_NOHOTKEYS turns off application-defined hotkey
// processing for as long as its window is foreground, so WM_HOTKEY is never
// generated for anyone. DOOM Eternal does exactly that (usage page 1 / usage 6,
// dwFlags=0x200), which is why recording, screenshot and overlay-toggle presses
// were lost there while the same hotkeys worked in other titles.
//
// A low-level keyboard hook runs ahead of that suppression. It consumes the
// keystroke on a match, which is both the RegisterHotKey behaviour and the
// reason the two paths can never both fire for one press: a consumed key
// produces no WM_HOTKEY at all. The hook lives on its own time-critical thread
// that does nothing but pump messages and never logs, so neither a busy
// controller thread nor a slow log write can stall the system input queue.
// Everything the hook thread observes is counted and reported from the
// controller thread by ReportHotkeyInputHookDiagnostics().

// Registers one configured hotkey with the system and reports whether the
// controller owns it. A combination another application registered first stays
// with that application: the keyboard path below only ever serves hotkeys this
// returned true for, so nothing is taken away from anyone.
bool RegisterConfiguredHotkey(int hotkeyId, const AppConfig::HotkeyConfig& hotkey, const char* name);

// Publishes the hotkeys the hook recognizes. Safe to call before Start and on
// every config reload.
void PublishHotkeyBindings(const AppConfig& config, const HotkeyOwnership& ownership);

// Starts the hook thread and routes matches to the host's delivery target
// (wParam = hotkey id, lParam = virtual key). The queue must already exist.
// Also registers the crash pre-dump callback that removes the hook before a
// crash dump suspends this process. Returns false when the hook cannot be
// installed; RegisterHotKey then remains the only delivery path, exactly as
// before this hook existed.
// Host-thread only. An active hook cannot be retargeted; stop it first.
bool StartHotkeyInputHook(HotkeyDeliveryTarget target);

// Stops the hook thread and uninstalls the hook. Idempotent. A capture that is still armed ends
// here without an end of its own, but a chord the hook already published stays for the engine to
// take: going away must not turn a recorded chord into a cancel.
void StopHotkeyInputHook();

// The module passed to SetWindowsHookEx as hMod: the one containing the hook procedure (the
// executable today, the runtime DLL once it lives in one).
HMODULE HotkeyInputHookModule();

// True while the hook is installed.
bool IsHotkeyInputHookActive();

// Hotkey presses the hook delivered since it started.
uint64_t GetHotkeyInputHookDeliveredCount();

// Logs what the hook thread counted since the previous call: presses that
// could not be delivered, callbacks that answered late (keyboard input on the
// whole desktop waited on CaptureEngine), re-arms, and hooks the system had
// already removed. Controller thread only; cheap when nothing changed.
void ReportHotkeyInputHookDiagnostics();

// ---- API 2.3 hotkey capture ------------------------------------------------------------
//
// Recording the next chord the user presses for a hotkey field (ce_hotkey_capture_begin). A
// capture is a second mode of the one hook above, never a second hook: while it runs, every key
// press is consumed, so neither a configured CaptureEngine hotkey nor a shortcut of the foreground
// application can fire from the chord being recorded. A chord that lets a key press through is the
// defect this mode exists to rule out. A release is consumed only when the capture consumed its
// press, because a key the user was already holding was never the capture's to take.
//
// Threads: Begin, Cancel and Take may be called from any thread; a cancel is answered on the
// calling thread because it has to say whether a capture ran. The hook thread only publishes what
// it saw - the virtual key and the modifiers - and never formats text or emits an event; that is
// the engine thread's work (Take + the engine's own events). The clock is passed in, on the
// GetTickCount64 scale, so capture behaviour is testable without waiting.

// How one capture ended. Captured carries the chord; the other two record nothing.
enum class HotkeyCaptureEnd : int32_t { None = 0, Captured, Canceled, TimedOut };

// One end, as the hook published it: the virtual key and the modifier state at that moment.
struct HotkeyCaptureEvent {
    HotkeyCaptureEnd end = HotkeyCaptureEnd::None;
    int vkey = 0;
    HotkeyModifierState modifiers;
};

// What one key event means to the hook's caller.
struct HotkeyCaptureKey {
    bool consume = false;       // the key must not reach the application or the hotkey path
    bool resetMatcher = false;  // first key after a capture: the matcher's key state is stale
};

// Longest config text a chord has: "CTRL+SHIFT+ALT+WIN+" and the longest key spelling, NUL
// included.
inline constexpr size_t kHotkeyComboTextCapacity = 40;

// True when the [Hotkeys] parser can spell `vkey` as a chord's key. A modifier is never a chord's
// key, and neither is a key the loader has no word for (media keys, OEM punctuation beyond the
// hyphen and equals keys), because a published chord has to be one the loader accepts.
bool IsHotkeyChordKey(int vkey);

// Writes the config text of a recorded chord into `buffer` ("CTRL+SHIFT+F10") and returns its
// length; 0 when `vkey` has no spelling or `buffer` is too small. The text is exactly what
// ParseHotkey reads back, so a captured chord can be written into [Hotkeys] unchanged.
size_t WriteHotkeyComboText(char* buffer, size_t capacity, int vkey, const HotkeyModifierState& modifiers);

// How long a capture is armed when the caller asks for 0. This module may not include the public C
// API header (tools/module_boundaries.json keeps runtime/api/ and runtime/desktop/ apart, and the
// desktop layer off include/cengine), so the value CE_HOTKEY_CAPTURE_TIMEOUT_DEFAULT_MS publishes is
// held equal to this one by tests/test_capi_hotkey_capture.cpp rather than by the preprocessor.
inline constexpr uint32_t kHotkeyCaptureTimeoutDefaultMs = 5000;

// Arms the capture for `timeoutMs` (0 = kHotkeyCaptureTimeoutDefaultMs) starting at `nowMs`.
// False when it did not arm: a capture runs, or the previous capture's end has not been taken yet -
// an unreported end still belongs to the begin that produced it. A runtime whose keyboard hook is
// not installed can never observe a chord: it refuses such a begin with CE_E_UNSUPPORTED instead of
// arming a capture that could only reach its timeout.
bool BeginHotkeyCapture(uint32_t timeoutMs, uint64_t nowMs);

// Ends a running capture as canceled (CE_E_INVALID_STATE when none runs, in which case the answer
// is false). The end is published for the engine to report.
bool CancelHotkeyCapture();

// Ends whatever the hook holds, without reporting it: for the runtime, or the hook, that goes away.
// The key bookkeeping it drops belongs to the hook thread, so it may only run while no hook thread
// does - the hook's own teardown after the thread joined, or a runtime that never installed one. An
// end the hook published and nobody took yet is dropped as well; the hook's own stop keeps it.
void DiscardHotkeyCapture();

// True while the capture runs and keys are consumed.
bool IsHotkeyCaptureArmed();

// Milliseconds left of an armed capture; 0 when it is not armed or its deadline has passed. The
// engine sleeps no longer than this, so a capture with no keystroke still ends on time.
uint32_t HotkeyCaptureRemainingMs(uint64_t nowMs);

// Ends an armed capture whose deadline has passed. The engine calls this on every tick; the hook
// itself checks the deadline too, so no key is consumed after it.
void ExpireHotkeyCapture(uint64_t nowMs);

// What one observed key means. The hook callback passes what the low-level hook saw, the clock and its own
// verdict from common/overlay/keyboard_hook_policy.h: `pastTimeout` is true when the system already passed
// the event on to the application. Everything else - the armed state, the published end and the release
// bookkeeping - is here, so the hook procedure stays a few microseconds. A press a capture consumed has its
// release consumed too, and a key that was already down when the capture armed keeps its release, so no
// application sees half a keystroke in either direction. That one verdict decides all of it: an event the
// application already has is never consumed, never booked for its release and never builds a chord.
HotkeyCaptureKey ObserveHotkeyCaptureKey(HotkeyKeyAction action, int vkey, const HotkeyModifierState& modifiers,
                                         uint64_t nowMs, bool pastTimeout);

// Consumes the published end: true once per capture, false when nothing ended. Engine thread.
bool TakeHotkeyCaptureEnd(HotkeyCaptureEvent& out);

// The event the hook sets when a capture ends, so the engine reports the chord in its next
// iteration instead of at its own wake-up. Null clears it. The runtime's own wake event.
void SetHotkeyCaptureWake(HANDLE wake);
