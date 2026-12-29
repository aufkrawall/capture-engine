#pragma once

// The thread's Steam null-callback recovery context and the scope that arms it.
// Included from dxgi_shared_internal.h after the shared state; do not include directly.

namespace DXGIShared {
struct SteamNullCallbackRecoveryContext {
    const char* context = "unknown";
    const char* reason = nullptr;
    void* hook = nullptr;
    void* bypass = nullptr;
    bool streamlineStackActive = false;
    bool pluginLookupGuardReady = false;
    // Set only while a guard on THIS thread is armed. The vectored handler is
    // process-wide, so this is what keeps it from acting on another thread's
    // fault.
    bool active = false;
};
}

namespace DXGIShared {
// Registers SteamOverlayInitVehHandler once for the process lifetime. It is
// inert unless the faulting thread has an armed recovery context, so there is no
// reason to add and remove a process-wide handler around every Present (which
// took the loader's vectored-handler lock and allocated twice per frame).
bool EnsureSteamNullCallbackRecoveryHandlerRegistered();
}

namespace DXGIShared {
class ScopedSteamNullCallbackRecoveryGuard {
public:
    ScopedSteamNullCallbackRecoveryGuard(bool enabled, const char* context, const char* reason, void* hook,
                                         void* bypass, bool streamlineStackActive, bool pluginLookupGuardReady)
        : previousContext_(dxgi_shared_s_steamNullCallbackRecoveryContext) {
        if (!enabled) {
            return;
        }

        if (!EnsureSteamNullCallbackRecoveryHandlerRegistered()) {
            HookLogImportant(
                "Guarded Steam Present hook failed to register the Steam null-callback VEH recovery "
                "(context=%s reason=%s hook=%p bypass=%p streamlineStack=%d pluginGuard=%d err=%lu)",
                context ? context : "unknown", reason ? reason : "Present", hook, bypass, streamlineStackActive ? 1 : 0,
                pluginLookupGuardReady ? 1 : 0, GetLastError());
            return;
        }
        // Registered before the thread-local context is armed: the process-wide handler asks this set first
        // (steam_recovery_armed_threads.h) and must never read thread-local storage of a thread that is not in it.
        const ce::steam_recovery::ArmResult armResult =
            ce::steam_recovery::g_armedThreads.Arm(GetCurrentThreadId(), &armedSlot_);
        if (armResult == ce::steam_recovery::ArmResult::kFull) {
            HookLogImportant("Guarded Steam Present hook could not arm Steam null-callback VEH recovery: no free "
                             "armed-thread slot (context=%s tid=0x%04lX)",
                             context ? context : "unknown", GetCurrentThreadId());
            return;
        }
        ownsArmedThread_ = armResult == ce::steam_recovery::ArmResult::kArmed;
        dxgi_shared_s_steamNullCallbackRecoveryContext = SteamNullCallbackRecoveryContext{
            context ? context : "unknown", reason, hook, bypass, streamlineStackActive, pluginLookupGuardReady, true,
        };
        armed_ = true;
        static std::atomic<int> s_guardInstallLogCount{0};
        const int logCount = s_guardInstallLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (logCount <= 20 || logCount == 50 || (logCount % 500) == 0) {
            HookLogImportant(
                "Guarded Steam Present hook armed Steam null-callback VEH recovery #%d "
                "(context=%s reason=%s hook=%p bypass=%p streamlineStack=%d pluginGuard=%d tid=0x%04lX)",
                logCount, context ? context : "unknown", reason ? reason : "Present", hook, bypass,
                streamlineStackActive ? 1 : 0, pluginLookupGuardReady ? 1 : 0, GetCurrentThreadId());
        }
    }

    ~ScopedSteamNullCallbackRecoveryGuard() {
        dxgi_shared_s_steamNullCallbackRecoveryContext = previousContext_;
        if (ownsArmedThread_) {
            ce::steam_recovery::g_armedThreads.Disarm(armedSlot_);
        }
    }

    ScopedSteamNullCallbackRecoveryGuard(const ScopedSteamNullCallbackRecoveryGuard&) = delete;
    ScopedSteamNullCallbackRecoveryGuard& operator=(const ScopedSteamNullCallbackRecoveryGuard&) = delete;

    bool IsInstalled() const {
        return armed_;
    }

private:
    SteamNullCallbackRecoveryContext previousContext_;
    bool armed_ = false;
    // The registration in ce::steam_recovery::g_armedThreads this guard made (an outer guard on the same
    // thread keeps its own).
    size_t armedSlot_ = ce::steam_recovery::kArmedThreadCapacity;
    bool ownsArmedThread_ = false;
};
}
