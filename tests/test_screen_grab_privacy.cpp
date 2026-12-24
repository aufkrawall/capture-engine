#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <semaphore>
#include <thread>
#include <wrl/client.h>
#include "common/capture/screen_grab_privacy.h"
#include "common/platform/realtime_thread_task.h"
#include "common/platform/runtime_process_identity.h"

namespace privacy = ce::screen_grab_privacy;
using Microsoft::WRL::ComPtr;

TEST(ScreenGrabPrivacyTest, FullscreenGeometryAcceptsWindowOrClientWithinTolerance) {
    const RECT monitor = {100, 50, 2020, 1130};
    RECT exactWindow = monitor;
    RECT tolerantClient = {92, 58, 2028, 1122};
    RECT tooSmall = {109, 50, 2020, 1130};

    EXPECT_TRUE(privacy::IsFullscreenGeometry(&exactWindow, nullptr, monitor));
    EXPECT_TRUE(privacy::IsFullscreenGeometry(nullptr, &tolerantClient, monitor));
    EXPECT_FALSE(privacy::IsFullscreenGeometry(&tooSmall, nullptr, monitor));
    EXPECT_FALSE(privacy::IsFullscreenGeometry(nullptr, nullptr, monitor));
}

TEST(ScreenGrabPrivacyTest, SnapshotMatchesOnlyTheSelectedWindowOrMonitor) {
    const HWND foreground = reinterpret_cast<HWND>(static_cast<uintptr_t>(1));
    const HMONITOR monitor = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    privacy::FullscreenFocusSnapshot snapshot{foreground, monitor, true, true, true};

    EXPECT_TRUE(privacy::SnapshotMatchesCaptureTarget(snapshot, foreground, nullptr));
    EXPECT_TRUE(privacy::SnapshotMatchesCaptureTarget(snapshot, nullptr, monitor));
    EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(
        snapshot, reinterpret_cast<HWND>(static_cast<uintptr_t>(3)), nullptr));
    EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(
        snapshot, nullptr, reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(4))));

    snapshot.stable = false;
    EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(snapshot, foreground, nullptr));
}

TEST(ScreenGrabPrivacyTest, RootWindowNormalizationMatchesChildToCaptureTarget) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND root = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 1, 1, nullptr, nullptr, instance,
                                      nullptr);
    ASSERT_NE(root, nullptr);
    const HWND child =
        CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 1, 1, root, nullptr, instance, nullptr);
    ASSERT_NE(child, nullptr);

    EXPECT_EQ(privacy::NormalizeRootWindow(child), root);
    EXPECT_EQ(privacy::NormalizeRootWindow(root), root);
    const HMONITOR monitor = MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST);
    ASSERT_NE(monitor, nullptr);
    EXPECT_TRUE(privacy::IsCaptureTargetValid(root, nullptr));
    EXPECT_TRUE(privacy::IsCaptureTargetValid(nullptr, monitor));
    EXPECT_FALSE(privacy::IsCaptureTargetValid(root, monitor));

    DestroyWindow(child);
    EXPECT_FALSE(privacy::IsCaptureTargetValid(child, nullptr));
    DestroyWindow(root);
}

TEST(ScreenGrabPrivacyTest, CloakedAndVirtualDesktopAndShellClassification) {
    EXPECT_FALSE(privacy::IsWindowCloaked(nullptr));
    EXPECT_FALSE(privacy::IsWindowCloaked(reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12345))));
    EXPECT_FALSE(privacy::IsWindowOnCurrentVirtualDesktop(nullptr));
    EXPECT_FALSE(privacy::IsWindowOnCurrentVirtualDesktop(reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12345))));
    EXPECT_FALSE(privacy::IsIgnoredShellWindow(nullptr));
    EXPECT_FALSE(privacy::IsIgnoredShellWindow(reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12345))));

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND normalWindow =
        CreateWindowExW(0, L"STATIC", L"NormalApp", WS_OVERLAPPEDWINDOW, 0, 0, 200, 200, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(normalWindow, nullptr);

    EXPECT_FALSE(privacy::IsWindowCloaked(normalWindow));
    EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(normalWindow));
    EXPECT_FALSE(privacy::IsIgnoredShellWindow(normalWindow));

    DestroyWindow(normalWindow);
}

// The runtime may be hosted by any process under any executable name (a client of cengine.dll), so the
// host's windows are recognised by the registered host PID, not by "captureengine.exe". This test
// process is not called captureengine.exe, which makes it the stand-in for such a host.
TEST(ScreenGrabPrivacyTest, WindowsOfTheRegisteredRuntimeHostAreIgnoredWhateverItsExecutableIsCalled) {
    struct HostGuard {
        HostGuard() { ce::runtime_identity::ClearHostForTests(); }
        ~HostGuard() { ce::runtime_identity::ClearHostForTests(); }
    } guard;

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    const HWND hostWindow = CreateWindowExW(0, L"STATIC", L"HostOverlay", WS_POPUP | WS_VISIBLE, 0, 0, screenWidth,
                                            screenHeight, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(hostWindow, nullptr);

    EXPECT_FALSE(privacy::IsIgnoredShellWindow(hostWindow)) << "no runtime registered: an ordinary window";

    // This process as the package's own application: its windows are CE's.
    wchar_t selfPath[MAX_PATH] = {};
    ASSERT_GT(GetModuleFileNameW(nullptr, selfPath, MAX_PATH), 0u);
    ce::runtime_identity::RegisterHost(GetCurrentProcessId(), selfPath, selfPath);
    EXPECT_TRUE(privacy::IsIgnoredShellWindow(hostWindow));
    EXPECT_FALSE(privacy::IsWindowFullscreenLike(hostWindow))
        << "a fullscreen-sized CE window must not pass for the user's fullscreen application";

    ce::runtime_identity::ClearHostForTests();
    EXPECT_FALSE(privacy::IsIgnoredShellWindow(hostWindow));
    DestroyWindow(hostWindow);
}

// A client that embeds the runtime is the registered host too, but a fullscreen window it owns is the client's:
// it must be classified like any other window, not treated as CE's (a client recording its own window would
// otherwise be blacked out). The role host image is another executable here, so this process is only the client.
TEST(ScreenGrabPrivacyTest, WindowsOfAnEmbeddingClientAreNotTheRuntimesWhenTheRoleHostIsAnotherImage) {
    struct HostGuard {
        HostGuard() { ce::runtime_identity::ClearHostForTests(); }
        ~HostGuard() { ce::runtime_identity::ClearHostForTests(); }
    } guard;

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    const HWND clientWindow = CreateWindowExW(0, L"STATIC", L"ClientWindow", WS_POPUP | WS_VISIBLE, 0, 0, screenWidth,
                                              screenHeight, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(clientWindow, nullptr);

    ce::runtime_identity::RegisterHost(GetCurrentProcessId(), L"C:\\Nowhere\\captureengine.exe");
    EXPECT_FALSE(privacy::IsIgnoredShellWindow(clientWindow))
        << "the embedding client's own window is not CE's";
    DestroyWindow(clientWindow);
}

TEST(ScreenGrabPrivacyTest, TaskViewAndDesktopClassesAreRejectedEvenWithFullscreenGeometry) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = L"WorkerW";
    ATOM atom = RegisterClassExW(&wc);
    if (!atom && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        atom = 1;
    }
    ASSERT_NE(atom, 0u);

    const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    const HWND desktopWindow = CreateWindowExW(0, L"WorkerW", L"", WS_POPUP | WS_VISIBLE, 0, 0,
                                               screenWidth, screenHeight, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(desktopWindow, nullptr);

    EXPECT_TRUE(privacy::IsIgnoredShellWindow(desktopWindow));
    EXPECT_FALSE(privacy::IsWindowFullscreenLike(desktopWindow));
    DestroyWindow(desktopWindow);
    UnregisterClassW(L"WorkerW", instance);

    wc.lpszClassName = L"XamlExplorerHostIslandWindow";
    ATOM atom2 = RegisterClassExW(&wc);
    if (!atom2 && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        atom2 = 1;
    }
    ASSERT_NE(atom2, 0u);
    const HWND taskViewWindow = CreateWindowExW(0, L"XamlExplorerHostIslandWindow", L"", WS_POPUP | WS_VISIBLE,
                                                0, 0, screenWidth, screenHeight, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(taskViewWindow, nullptr);
    EXPECT_TRUE(privacy::IsIgnoredShellWindow(taskViewWindow));
    EXPECT_FALSE(privacy::IsWindowFullscreenLike(taskViewWindow));
    DestroyWindow(taskViewWindow);
    UnregisterClassW(L"XamlExplorerHostIslandWindow", instance);
}

TEST(ScreenGrabPrivacyTest, GateFailsClosedAndWaitsForPostFocusFrame) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(true);

    auto decision = gate.Evaluate(true, true, false, 100, true, 100);
    EXPECT_TRUE(decision.useBlackFrame);
    EXPECT_TRUE(decision.waitingForSafeFrame);

    decision = gate.Evaluate(true, true, true, 200, true, 199);
    EXPECT_TRUE(decision.focusReacquired);
    EXPECT_TRUE(decision.useBlackFrame);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 200);

    decision = gate.Evaluate(true, true, true, 210, false, 0);
    EXPECT_TRUE(decision.useBlackFrame);

    decision = gate.Evaluate(true, true, true, 220, true, 200);
    EXPECT_TRUE(decision.exitedBlackout);
    EXPECT_FALSE(decision.useBlackFrame);
    EXPECT_EQ(gate.ResumeWaitMaxQpc(), 20u);

    gate.CommitOutput(false);
    decision = gate.Evaluate(true, true, true, 225, false, 0);
    EXPECT_FALSE(decision.useBlackFrame);
    decision = gate.Evaluate(true, true, false, 230, false, 0);
    EXPECT_TRUE(decision.enteredBlackout);
    EXPECT_TRUE(decision.useBlackFrame);
    gate.CommitOutput(true);
    EXPECT_TRUE(gate.LastOutputWasBlack());
    EXPECT_EQ(gate.BlackFrames(), 1u);
}

TEST(ScreenGrabPrivacyTest, AmbiguousObservationAndTargetResetRemainFailClosed) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(true);

    auto decision = gate.Evaluate(true, false, false, 100, true, 100);
    EXPECT_TRUE(decision.useBlackFrame);
    EXPECT_EQ(gate.AmbiguousObservations(), 1u);

    decision = gate.Evaluate(true, true, true, 200, true, 200);
    ASSERT_FALSE(decision.useBlackFrame);
    gate.CommitOutput(false);

    gate.ResetTarget();
    decision = gate.Evaluate(true, true, true, 300, true, 299);
    EXPECT_TRUE(decision.useBlackFrame);
    EXPECT_TRUE(decision.waitingForSafeFrame);
    decision = gate.Evaluate(true, true, true, 301, true, 300);
    EXPECT_FALSE(decision.useBlackFrame);
}

// Regression: warmup builds the WGC look-ahead reservoir that the live handoff keeps.
// Before warmup observation existed, the first live evaluation opened the verified-focus
// interval at "now", which is newer than every reservoir frame, so a recording that was
// started with the capture target already focused began with a reservoir-long blackout.
TEST(ScreenGrabPrivacyTest, WarmupObservationRevealsTheReservoirItVerified) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(true);

    auto observed = gate.Observe(true, true, true, 100);
    EXPECT_TRUE(observed.focusReacquired);
    EXPECT_TRUE(observed.enteredBlackout);
    EXPECT_FALSE(observed.useBlackFrame);
    EXPECT_TRUE(observed.waitingForSafeFrame);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 100);

    // Repeated warmup ticks with the same verified focus must not re-arm the interval.
    observed = gate.Observe(true, true, true, 300);
    EXPECT_FALSE(observed.focusReacquired);
    EXPECT_FALSE(observed.enteredBlackout);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 100);

    // The first live frame is reservoir content captured long before the handoff but
    // after the verified interval opened, so it is revealed without a black frame.
    const auto live = gate.Evaluate(true, true, true, 1000, true, 670);
    EXPECT_TRUE(live.exitedBlackout);
    EXPECT_FALSE(live.useBlackFrame);
    EXPECT_EQ(gate.BlackFrames(), 0u);
}

TEST(ScreenGrabPrivacyTest, WarmupFocusLossStillBlanksTheReservoirCapturedWhileUnfocused) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(true);

    EXPECT_TRUE(gate.Observe(true, true, true, 100).focusReacquired);
    // Focus left the capture target mid-warmup: everything buffered so far is unsafe.
    auto observed = gate.Observe(true, true, false, 200);
    EXPECT_TRUE(observed.waitingForSafeFrame);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 0);
    // Reacquired later in warmup: the interval restarts at the reacquisition.
    observed = gate.Observe(true, true, true, 400);
    EXPECT_TRUE(observed.focusReacquired);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 400);

    auto live = gate.Evaluate(true, true, true, 500, true, 150);
    EXPECT_TRUE(live.useBlackFrame);
    gate.CommitOutput(true);
    live = gate.Evaluate(true, true, true, 520, true, 410);
    EXPECT_TRUE(live.exitedBlackout);
    EXPECT_FALSE(live.useBlackFrame);
    EXPECT_EQ(gate.BlackFrames(), 1u);
}

TEST(ScreenGrabPrivacyTest, WarmupObservationNeverRevealsWithoutAVerifiedFocus) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(true);

    const auto ambiguous = gate.Observe(true, false, false, 100);
    EXPECT_FALSE(ambiguous.useBlackFrame);
    EXPECT_TRUE(ambiguous.waitingForSafeFrame);
    EXPECT_EQ(gate.AmbiguousObservations(), 1u);
    EXPECT_EQ(gate.SafeFrameThresholdQpc(), 0);

    // A frame arriving while focus is still unverified stays black.
    EXPECT_TRUE(gate.Evaluate(true, false, false, 200, true, 150).useBlackFrame);

    // Disabled gate and inject paths never observe.
    privacy::FocusPrivacyGate disabled;
    disabled.Reset(false);
    EXPECT_FALSE(disabled.Observe(true, true, true, 100).waitingForSafeFrame);
    privacy::FocusPrivacyGate injectPath;
    injectPath.Reset(true);
    EXPECT_FALSE(injectPath.Observe(false, true, true, 100).waitingForSafeFrame);
    EXPECT_EQ(injectPath.SafeFrameThresholdQpc(), 0);
}

TEST(ScreenGrabPrivacyTest, DisabledAndInjectPathsRemainVisible) {
    privacy::FocusPrivacyGate gate;
    gate.Reset(false);
    EXPECT_FALSE(gate.Evaluate(true, false, false, 100, false, 0).useBlackFrame);

    gate.Reset(true);
    EXPECT_FALSE(gate.Evaluate(false, false, false, 100, false, 0).useBlackFrame);
}

namespace {

bool CreateTestDevice(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL selected = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 1, D3D11_SDK_VERSION,
                                   &device, &selected, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 1, D3D11_SDK_VERSION, &device,
                               &selected, &context);
    }
    return SUCCEEDED(hr);
}

std::array<uint8_t, 8> ReadFirstPixel(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture) {
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
    context->CopyResource(staging.Get(), texture);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    EXPECT_TRUE(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
    std::array<uint8_t, 8> pixel = {};
    std::memcpy(pixel.data(), mapped.pData, pixel.size());
    context->Unmap(staging.Get(), 0);
    return pixel;
}

}  // namespace

TEST(ScreenGrabPrivacyTest, BlackTextureCacheProducesOpaqueBlackForSupportedFormats) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ASSERT_TRUE(CreateTestDevice(device, context));

    privacy::BlackFrameTextureCache cache;
    uint64_t previousGeneration = 0;
    for (const DXGI_FORMAT format :
         {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = 4;
        desc.Height = 4;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> reference;
        ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &reference))) << format;

        ASSERT_TRUE(cache.Prepare(reference.Get())) << format;
        EXPECT_GT(cache.Generation(), previousGeneration);
        previousGeneration = cache.Generation();
        ASSERT_TRUE(cache.Prepare(reference.Get())) << format;
        EXPECT_EQ(cache.Generation(), previousGeneration);
        const auto pixel = ReadFirstPixel(device.Get(), context.Get(), cache.Get());
        if (format == DXGI_FORMAT_B8G8R8A8_UNORM) {
            EXPECT_EQ(pixel[0], 0u);
            EXPECT_EQ(pixel[1], 0u);
            EXPECT_EQ(pixel[2], 0u);
            EXPECT_EQ(pixel[3], 0xffu);
        } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
            uint32_t packed = 0;
            std::memcpy(&packed, pixel.data(), sizeof(packed));
            EXPECT_EQ(packed, 0xc0000000u);
        } else {
            uint16_t channels[4] = {};
            std::memcpy(channels, pixel.data(), sizeof(channels));
            EXPECT_EQ(channels[0], 0u);
            EXPECT_EQ(channels[1], 0u);
            EXPECT_EQ(channels[2], 0u);
            EXPECT_EQ(channels[3], 0x3c00u);
        }
    }
    cache.Reset();
    EXPECT_EQ(cache.Get(), nullptr);
}

TEST(ScreenGrabPrivacyTest, VirtualDesktopQueryRecoversAfterLateComInitialization) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND window =
        CreateWindowExW(0, L"STATIC", L"LateComTest", WS_OVERLAPPEDWINDOW, 0, 0, 200, 200, nullptr, nullptr, instance, nullptr);
    ASSERT_NE(window, nullptr);

    std::thread t([&]() {
        // Query on uninitialized thread: must not crash, falls back safely to true
        EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(window));

        // Now initialize COM on this thread
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        EXPECT_TRUE(SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE);

        // Query again: should succeed and not be blocked by a permanent failure latch
        EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(window));

        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
    });
    t.join();

    DestroyWindow(window);
}

TEST(ScreenGrabPrivacyTest, VirtualDesktopQuerySurvivesApartmentTeardownBetweenCalls) {
    // A COM interface pointer is only valid while the apartment that created it
    // lives. CaptureEngine does not own this thread's apartment: USER32's
    // text-services hook calls CoInitialize/CoUninitialize on its own while
    // ordinary window messages are processed, and the balancing CoUninitialize
    // takes the process's COM state down with it - CClassCache unloads every
    // in-process server. Caching the manager across that boundary left a vtable
    // pointing into unmapped memory and the next query faulted with 0xC0000005.
    //
    // This does explicitly, on a thread of its own, what Windows was doing
    // incidentally: query, tear the apartment down, query again.
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND window = CreateWindowExW(0, L"STATIC", L"ApartmentTeardownTest", WS_OVERLAPPEDWINDOW, 0, 0, 200, 200,
                                        nullptr, nullptr, instance, nullptr);
    ASSERT_NE(window, nullptr);

    std::thread worker([&]() {
        const HRESULT first = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ASSERT_TRUE(SUCCEEDED(first));
        // Populates whatever the implementation keeps for the next call.
        EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(window));

        // The apartment goes away, and with it every in-process COM server.
        CoUninitialize();

        const HRESULT second = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ASSERT_TRUE(SUCCEEDED(second));
        // Before the fix this faulted reading the freed server's vtable.
        EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(window));
        CoUninitialize();

        // Also exercised without an apartment at all: the query must degrade to
        // "cannot prove it is elsewhere" rather than fault or latch itself off.
        EXPECT_TRUE(privacy::IsWindowOnCurrentVirtualDesktop(window));
    });
    worker.join();

    DestroyWindow(window);
}

namespace {

// Stands in for the shell: every question waits until the test lets it be answered.
struct ScriptedShell {
    std::counting_semaphore<> entered{0};
    std::counting_semaphore<> release{0};
    std::atomic<bool> onCurrentDesktop{true};
    std::atomic<HWND> lastWindow{nullptr};
    std::atomic<int> questions{0};

    privacy::VirtualDesktopWatch::Question Question() {
        return [this](HWND window) {
            lastWindow.store(window);
            questions.fetch_add(1);
            entered.release();
            release.acquire();
            return onCurrentDesktop.load();
        };
    }
};

std::atomic<uint64_t> g_watchNowMs{0};
uint64_t WatchNowMs() {
    return g_watchNowMs.load();
}

HWND g_foreground = nullptr;
HWND WINAPI Foreground() {
    return g_foreground;
}

HWND FakeWindow(uintptr_t value) {
    return reinterpret_cast<HWND>(value);
}

// The answer is published by the watch's thread right after the shell returned.
privacy::DesktopAnswer AnswerOtherThan(privacy::VirtualDesktopWatch& watch, HWND window,
                                       privacy::DesktopAnswer previous) {
    privacy::DesktopAnswer answer = watch.Ask(window);
    while (answer == previous) {
        std::this_thread::yield();
        answer = watch.Ask(window);
    }
    return answer;
}

void WaitForAnswers(const privacy::VirtualDesktopWatch& watch, uint64_t count) {
    while (watch.Snapshot().answers < count)
        std::this_thread::yield();
}

}  // namespace

TEST(VirtualDesktopWatchTest, AskingNeverWaitsForTheShell) {
    g_watchNowMs = 1000;
    ScriptedShell shell;
    privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);

    // The shell does not answer at all here; if a call waited for it, this test would never end.
    EXPECT_EQ(watch.Ask(FakeWindow(1)), privacy::DesktopAnswer::kPending);
    shell.entered.acquire();
    for (int frame = 0; frame < 1000; ++frame) {
        g_watchNowMs += 8;
        ASSERT_EQ(watch.Ask(FakeWindow(1)), privacy::DesktopAnswer::kPending);
    }
    EXPECT_EQ(shell.questions.load(), 1) << "an open question is not asked again";

    shell.release.release();
    EXPECT_EQ(AnswerOtherThan(watch, FakeWindow(1), privacy::DesktopAnswer::kPending),
              privacy::DesktopAnswer::kCurrent);
    shell.release.release(4);
}

TEST(VirtualDesktopWatchTest, ARenewedQuestionKeepsTheOldAnswerUntilTheNewOneIsThere) {
    g_watchNowMs = 1000;
    ScriptedShell shell;
    privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);
    watch.Ask(FakeWindow(1));
    shell.release.release();
    ASSERT_EQ(AnswerOtherThan(watch, FakeWindow(1), privacy::DesktopAnswer::kPending),
              privacy::DesktopAnswer::kCurrent);
    shell.entered.acquire();

    g_watchNowMs += privacy::VirtualDesktopWatch::kRefreshMs - 1;
    EXPECT_EQ(watch.Ask(FakeWindow(1)), privacy::DesktopAnswer::kCurrent);
    EXPECT_FALSE(shell.entered.try_acquire()) << "asked again too early";

    shell.onCurrentDesktop = false;
    g_watchNowMs += 1;
    EXPECT_EQ(watch.Ask(FakeWindow(1)), privacy::DesktopAnswer::kCurrent);
    shell.entered.acquire();
    EXPECT_EQ(watch.Ask(FakeWindow(1)), privacy::DesktopAnswer::kCurrent) << "the shell has not answered yet";
    shell.release.release();
    EXPECT_EQ(AnswerOtherThan(watch, FakeWindow(1), privacy::DesktopAnswer::kCurrent),
              privacy::DesktopAnswer::kOther);

    // And back: a wrong answer during a desktop switch must not keep a recording black.
    shell.onCurrentDesktop = true;
    g_watchNowMs += privacy::VirtualDesktopWatch::kRefreshMs;
    shell.release.release();
    EXPECT_EQ(AnswerOtherThan(watch, FakeWindow(1), privacy::DesktopAnswer::kOther),
              privacy::DesktopAnswer::kCurrent);
    shell.release.release(4);
}

TEST(VirtualDesktopWatchTest, AnAnswerCountsOnlyForTheWindowItWasAskedAbout) {
    g_watchNowMs = 1000;
    ScriptedShell shell;
    privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);
    watch.Ask(FakeWindow(1));
    shell.entered.acquire();

    // Another window comes to the front while the first question is still open.
    EXPECT_EQ(watch.Ask(FakeWindow(2)), privacy::DesktopAnswer::kPending);
    shell.release.release();
    shell.entered.acquire();
    EXPECT_EQ(shell.lastWindow.load(), FakeWindow(2));
    WaitForAnswers(watch, 1);
    EXPECT_EQ(watch.Ask(FakeWindow(2)), privacy::DesktopAnswer::kPending) << "that was the answer about window 1";

    shell.onCurrentDesktop = false;
    shell.release.release();
    EXPECT_EQ(AnswerOtherThan(watch, FakeWindow(2), privacy::DesktopAnswer::kPending),
              privacy::DesktopAnswer::kOther);

    // Out of the front for a moment: the old answer is void, even for the same window.
    watch.Forget();
    EXPECT_EQ(watch.Ask(FakeWindow(2)), privacy::DesktopAnswer::kPending);
    shell.release.release(4);
}

// Handles are 32 bits wide and Windows sign-extends them, so one with its top bit set has to come back as the same HWND.
TEST(VirtualDesktopWatchTest, AsksAboutTheSameHandleEvenWithItsTopBitSet) {
    g_watchNowMs = 1000;
    ScriptedShell shell;
    privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);
    const HWND window = static_cast<HWND>(LongToHandle(static_cast<LONG>(0x80010002u)));
    watch.Ask(window);
    shell.entered.acquire();
    EXPECT_EQ(shell.lastWindow.load(), window);
    shell.release.release(4);
}

TEST(VirtualDesktopWatchTest, CountsAnswersAndEndsWhileOneIsPending) {
    g_watchNowMs = 1000;
    ScriptedShell shell;
    {
        privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);
        watch.Ask(FakeWindow(1));
        shell.release.release();
        WaitForAnswers(watch, 1);
        EXPECT_EQ(watch.Snapshot().answers, 1u);
        watch.Forget();
        watch.Ask(FakeWindow(3));
        shell.entered.acquire();
        shell.entered.acquire();
        shell.release.release();
    }
    EXPECT_EQ(shell.questions.load(), 2);
}

TEST(ScreenGrabPrivacyTest, TheFocusStaysUnreliableUntilTheVirtualDesktopIsKnown) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Game", WS_POPUP | WS_VISIBLE, 0, 0,
                                        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), nullptr, nullptr,
                                        instance, nullptr);
    ASSERT_NE(window, nullptr);
    if (privacy::IsWindowCloaked(window)) {
        DestroyWindow(window);
        GTEST_SKIP() << "no visible desktop in this session";
    }
    g_watchNowMs = 1000;
    ScriptedShell shell;
    {
        privacy::VirtualDesktopWatch watch(shell.Question(), WatchNowMs);
        g_foreground = window;
        const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);

        // The shell is silent: the call returns all the same, and the output stays black.
        privacy::FullscreenFocusSnapshot focus = privacy::CaptureStableFullscreenFocus(watch, Foreground);
        EXPECT_TRUE(focus.desktopPending);
        EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(focus, nullptr, monitor));

        shell.release.release();
        do {
            focus = privacy::CaptureStableFullscreenFocus(watch, Foreground);
        } while (focus.desktopPending);
        EXPECT_TRUE(privacy::SnapshotMatchesCaptureTarget(focus, nullptr, monitor));

        // Nothing in front for one frame, then the same window again: only a new answer may show it.
        g_foreground = nullptr;
        focus = privacy::CaptureStableFullscreenFocus(watch, Foreground);
        EXPECT_FALSE(focus.desktopPending);
        EXPECT_FALSE(focus.stable);
        g_foreground = window;
        focus = privacy::CaptureStableFullscreenFocus(watch, Foreground);
        EXPECT_TRUE(focus.desktopPending);
        EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(focus, nullptr, monitor));

        // The shell says it is on another desktop.
        shell.onCurrentDesktop = false;
        shell.release.release();
        do {
            focus = privacy::CaptureStableFullscreenFocus(watch, Foreground);
        } while (focus.desktopPending);
        EXPECT_FALSE(focus.classificationReliable);
        EXPECT_FALSE(privacy::SnapshotMatchesCaptureTarget(focus, nullptr, monitor));
        shell.release.release(4);
    }
    g_foreground = nullptr;
    DestroyWindow(window);
}

// Not a pass/fail test: how long the check holds a capture thread, at 120 Hz and with the real shell. Fill the CPU with
// something else, then: unit_tests.exe --gtest_also_run_disabled_tests --gtest_filter=*HoldsTheCaptureThread*
TEST(ScreenGrabPrivacyBenchmark, DISABLED_HoldsTheCaptureThread) {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);  // as the media process
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    const HWND window = privacy::NormalizeRootWindow(GetForegroundWindow());
    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    const auto nowMs = [&] {
        LARGE_INTEGER value = {};
        QueryPerformanceCounter(&value);
        return static_cast<double>(value.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    };
    privacy::VirtualDesktopWatch watch;
    double watchedMax = 0.0;
    double directMax = 0.0;
    std::thread capture([&] {
        const ce::platform::RealtimeThreadTask realtime(L"Pro Audio", AVRT_PRIORITY_HIGH);
        const bool threadCom = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        const HANDLE timer =
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        for (int frame = 0; timer && frame < 8 * 120; ++frame) {
            const double start = nowMs();
            privacy::CaptureStableFullscreenFocus(watch);
            const double watched = nowMs();
            privacy::IsWindowOnCurrentVirtualDesktop(window);
            const double direct = nowMs();
            watchedMax = std::max(watchedMax, watched - start);
            directMax = std::max(directMax, direct - watched);
            LARGE_INTEGER wait = {};
            wait.QuadPart = -83'333;
            SetWaitableTimer(timer, &wait, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 50);
        }
        if (timer)
            CloseHandle(timer);
        if (threadCom)
            CoUninitialize();
    });
    capture.join();
    const auto stats = watch.Snapshot();
    std::cout << "{\"checkMaxMs\":" << watchedMax << ",\"directQuestionMaxMs\":" << directMax
              << ",\"answers\":" << stats.answers << ",\"slowAnswers\":" << stats.slowAnswers
              << ",\"longestAnswerMs\":" << stats.longestUs / 1000.0 << "}" << std::endl;
    if (com)
        CoUninitialize();
}
