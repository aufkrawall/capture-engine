// The CaptureEngine app as a client of the runtime's public C API (include/cengine/cengine.hpp): the tray, the
// console handler, --launch and --auto-record. Everything else (helpers, recording, hotkeys, desktop overlay,
// screenshots, settings) runs inside the runtime; this thread only reacts to its events and pumps the tray.
#include "frontend/app/frontend_main.h"

#include "frontend/app/auto_record.h"
#include "frontend/app/desktop_user_open.h"
#include "frontend/app/instance_wake.h"
#include "frontend/app/runtime_notice.h"
#include "frontend/app/setup_requests.h"
#include "frontend/app/command_line.h"
#include "frontend/tray/tray.h"
#include "frontend/webui/webui_controller.h"
#include "include/cengine/cengine.hpp"

#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

// The frontend's own log lines. Once the runtime exists they go to its log (ce_runtime_log, tagged with the client
// name). Lines written before create are kept and emitted right after it. Without a runtime log (create failed, or
// the runtime is already gone) they go to the debugger instead.
class FrontendLog {
public:
    void Write(cengine::LogLevel level, const std::string& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (state_) {
            case State::Pending:
                pending_.push_back({level, message});
                break;
            case State::Attached:
                (void)runtime_->log(level, message);
                break;
            case State::Closed:
                OutputDebugStringA((message + "\n").c_str());
                break;
        }
    }

    void Attach(cengine::Runtime& runtime) {
        std::lock_guard<std::mutex> lock(mutex_);
        runtime_ = &runtime;
        state_ = State::Attached;
        for (const Line& line : pending_)
            (void)runtime.log(line.level, line.text);
        pending_.clear();
    }

    // Lines still pending go to the debugger, and so does everything written from now on.
    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const Line& line : pending_)
            OutputDebugStringA((line.text + "\n").c_str());
        pending_.clear();
        runtime_ = nullptr;
        state_ = State::Closed;
    }

private:
    enum class State { Pending, Attached, Closed };
    struct Line {
        cengine::LogLevel level;
        std::string text;
    };

    std::mutex mutex_;
    State state_ = State::Pending;
    cengine::Runtime* runtime_ = nullptr;
    std::vector<Line> pending_;
};

FrontendLog& FrontendLogSink() {
    static FrontendLog log;
    return log;
}

// The raw handle, not the wrapper: the handler thread may run while the main thread destroys the runtime, and the
// C ABI answers a stale handle with CE_E_INVALID_ARGUMENT, while the wrapper's own fields are not shared state.
std::atomic<ce_runtime_t*> g_ConsoleRuntime{nullptr};

BOOL WINAPI ControllerConsoleHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT ||
        ctrlType == CTRL_LOGOFF_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        FrontendLogSink().Write(cengine::LogLevel::Info,
                                "[Controller] Console event " + std::to_string(ctrlType) + " received. Cleaning up...");
        if (ce_runtime_t* runtime = g_ConsoleRuntime.load())
            (void)ce_runtime_request_shutdown(runtime);
        return TRUE;
    }
    return FALSE;
}

// The runtime API takes UTF-8 paths; an unpaired surrogate yields an empty string (the runtime then refuses it).
std::string WideToUtf8(const std::wstring& text) {
    if (text.empty())
        return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};
    std::string utf8(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), utf8.data(), size,
                        nullptr, nullptr);
    return utf8;
}

// The folder of captureengine.exe: the package the runtime runs from.
std::wstring PackageDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0)
            return {};
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);
    }
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

// A relative --config= names a file relative to the working directory, as it always did.
std::wstring AbsolutePath(const std::wstring& path) {
    const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (required == 0)
        return {};
    std::wstring absolute(required, L'\0');
    const DWORD length = GetFullPathNameW(path.c_str(), required, absolute.data(), nullptr);
    if (length == 0 || length >= required)
        return {};
    absolute.resize(length);
    return absolute;
}

// --restart-from-pid=: the instance being replaced still holds the session; give it 5 s to leave, then end it. The
// frontend's own policy (the runtime never terminates a process).
void WaitForPriorInstance(uint32_t priorPid, FrontendLog& log) {
    const HANDLE prior = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, priorPid);
    if (!prior)
        return;
    log.Write(cengine::LogLevel::Info, "[Controller] Waiting for prior instance (PID " + std::to_string(priorPid) +
                                           ") to exit...");
    if (WaitForSingleObject(prior, 5000) == WAIT_TIMEOUT) {
        log.Write(cengine::LogLevel::Warning, "[Controller] Prior instance did not exit in 5s; terminating it");
        TerminateProcess(prior, 0);
        WaitForSingleObject(prior, 1000);
    }
    CloseHandle(prior);
}

// Prefer performance cores for the app's own threads (Windows 11 EcoQoS); the helpers opt out themselves.
void DisablePowerThrottling() {
    PROCESS_POWER_THROTTLING_STATE state = {};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty())
        return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

// A [UI] switch, read through the C API after READY (DR-31: the runtime owns the schema). A key the settings do not
// store answers with `fallback`, which is the schema default; an unreadable one warns and does the same.
bool ReadUiSetting(ce_runtime_t* runtime, const char* key, bool fallback) {
    char value[16] = {};
    size_t needed = 0;
    const ce_status_t status = ce_settings_get(runtime, "UI", key, value, sizeof(value), &needed);
    if (status == CE_E_NOT_FOUND)
        return fallback;
    if (status != CE_OK) {
        FrontendLogSink().Write(cengine::LogLevel::Warning,
                                std::string("[WebUI] Could not read UI.") + key + "; using the default");
        return fallback;
    }
    std::string text(value);
    for (char& character : text)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    // The same spellings common/config/config_load_internal.h accepts, and an unknown one keeps the default there
    // too: guessing "false" would make the app disagree with its own settings UI about the same file.
    if (text == "true" || text == "1" || text == "yes" || text == "on")
        return true;
    if (text == "false" || text == "0" || text == "no" || text == "off")
        return false;
    return fallback;
}

}  // namespace

bool TryWakeRunningFrontendFromLaunch() {
    // Only a launch that could itself be an "open the app" click wakes the running instance; --launch, --config=,
    // --auto-record=, --ce-*, --mode=, --license, --list-monitors and --restart-from-pid= keep their own behaviour
    // (llm-wiki/webui.md, invariant 4.1).
    const ce::frontend::FrontendOptions cli = ce::frontend::ParseCommandLine(GetCommandLineW());
    if (!cli.AllowsWake())
        return false;
    // --silent and --autostart say "run quietly", so they ask whether an instance is running but never request the
    // page: waking one to open a tab would contradict the token the user (or a Run entry) passed.
    const ce::frontend::WakeIntent intent = (cli.silentToken || cli.autostartToken) ? ce::frontend::WakeIntent::Quiet
                                                                                  : ce::frontend::WakeIntent::Open;
    const ce::frontend::WakeResult result = ce::frontend::TryWakeRunningFrontend({}, {}, intent);
    if (result == ce::frontend::WakeResult::Woken) {
        FrontendLogSink().Write(cengine::LogLevel::Info, "[WebUI] open requested (source: wake)");
        return true;
    }
    if (result == ce::frontend::WakeResult::Failed)
        FrontendLogSink().Write(cengine::LogLevel::Warning, "[WebUI] the running instance did not answer the wake");
    return false;
}

int FrontendMain(HINSTANCE hInstance) {
    using AutoRecordStep = ce::frontend::AutoRecordScript::Step;
    // An external launcher may have requested process-start feedback: clear it before anything slow.
    PrimeStartupCursor();
    const ce::frontend::FrontendOptions cli = ce::frontend::ParseCommandLine(GetCommandLineW());
    const std::wstring packageDir = PackageDirectory();
    if (cli.showLicense) {
        ShellExecuteW(nullptr, L"open", (packageDir + L"\\LICENSE.txt").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return 0;
    }
    const std::wstring settingsFile =
        cli.config == ce::frontend::ConfigArgumentStatus::Supplied ? AbsolutePath(cli.configPath)
                                                                  : packageDir + L"\\config.ini";
    if (cli.config == ce::frontend::ConfigArgumentStatus::Invalid || settingsFile.empty() || packageDir.empty()) {
        OutputDebugStringA("[CaptureEngine] Invalid runtime executable/configuration paths\n");
        return 1;
    }
    FrontendLog& frontendLog = FrontendLogSink();
    frontendLog.Write(cengine::LogLevel::Info, "[Controller] Starting...");
    for (const std::string& warning : cli.warnings)
        frontendLog.Write(cengine::LogLevel::Warning, warning);
    if (!cli.launchCommand.empty())
        frontendLog.Write(cengine::LogLevel::Info, "[Launcher] Deferred launch path: " + cli.launchCommand);
    DisablePowerThrottling();
    if (cli.restartFromPid != 0)
        WaitForPriorInstance(cli.restartFromPid, frontendLog);

    cengine::Runtime runtime;
    bool quitRequested = false;
    // The app's setup requests (tray items, startup driver offer); every answer is handled on this thread.
    ce::frontend::SetupRequests setup;

    // The web UI (llm-wiki/webui.md). Declared before the tray so a click that arrives before the runtime exists is
    // remembered and answered once it is READY; the controller itself is created right after Runtime::create, because
    // the server talks to the runtime through its handle.
    std::unique_ptr<ce::frontend::webui::WebUiController> webUi;
    bool runtimeReady = false;
    bool openUiWhenReady = false;
    std::string lastOpenSource;
    auto openWebUi = [&](const char* source) {
        if (!runtimeReady || !webUi) {
            openUiWhenReady = true;
            lastOpenSource = source;
            return;
        }
        std::string url;
        std::string error;
        if (!webUi->OpenPage(url, error)) {
            frontendLog.Write(cengine::LogLevel::Error, std::string("[WebUI] could not open the page: ") + error);
            return;
        }
        frontendLog.Write(cengine::LogLevel::Info, std::string("[WebUI] open requested (source: ") + source + ")");
        const ce::frontend::OpenResult opened = ce::frontend::OpenForDesktopUser(Utf8ToWide(url));
        if (!opened.opened)
            frontendLog.Write(cengine::LogLevel::Warning, "[WebUI] open failed: " + opened.description);
    };

    // Give Explorer a real UI owner before registration or child startup can extend the launch-feedback cursor.
    // The window remains hidden and inactive.
    frontendLog.Write(cengine::LogLevel::Info, "[Controller] Creating tray icon...");
    TrayIcon::Callbacks trayCallbacks;
    trayCallbacks.onQuit = [&]() {
        quitRequested = true;
        if (runtime)
            (void)runtime.requestShutdown();
    };
    trayCallbacks.onOpenUi = [&]() { openWebUi("tray"); };
    // A second launch posts the wake message; the source is named so the log says where the page came from.
    trayCallbacks.onWake = [&]() { openWebUi("wake"); };
    trayCallbacks.onOpenConfig = [&]() {
        const ce::frontend::OpenResult opened = ce::frontend::OpenForDesktopUser(settingsFile);
        frontendLog.Write(opened.opened ? cengine::LogLevel::Info : cengine::LogLevel::Warning,
                          "[Controller] Open config: " + opened.description);
    };
    trayCallbacks.recordingInputs = [&]() {
        ce::frontend::TrayRecordingInputs inputs;
        inputs.ready = runtimeReady;
        inputs.streamingAvailable = runtimeReady && runtime.status().value.streaming_available != 0;
        return inputs;
    };
    trayCallbacks.onStartRecording = [&]() {
        if (runtime)
            (void)runtime.startRecording(cengine::Mode::Video, "tray start recording");
    };
    trayCallbacks.onStartStreaming = [&]() {
        if (runtime)
            (void)runtime.startRecording(cengine::Mode::Stream, "tray start streaming");
    };
    trayCallbacks.onStopRecording = [&]() {
        if (runtime)
            (void)runtime.stopRecording("tray stop");
    };
    // The Replay Buffer items drive the same commands the hotkeys do; the runtime owns what they mean.
    trayCallbacks.onToggleReplay = [&]() {
        if (runtime)
            (void)runtime.toggleRecording(cengine::Mode::ReplayBuffer, "tray toggle replay");
    };
    trayCallbacks.onSaveReplay = [&]() {
        if (runtime)
            (void)runtime.saveReplay("tray save replay");
    };
    trayCallbacks.setupState = [&]() { return setup.State(runtime); };
    trayCallbacks.onSetupCommand = [&](ce::frontend::TrayCommand command) {
        if (runtime)
            setup.Command(runtime, command);
    };
    trayCallbacks.log = [](int32_t level, const char* message) {
        FrontendLogSink().Write(static_cast<cengine::LogLevel>(level), message);
    };
    auto tray = std::make_unique<TrayIcon>(hInstance, std::move(trayCallbacks));
    PrimeStartupCursor();

    // The package (captureengine.exe) is the runtime's own module directory; --config= names another settings file.
    cengine::Options options;
    options.clientName = "CaptureEngine";
    if (cli.config == ce::frontend::ConfigArgumentStatus::Supplied)
        options.settingsPath = WideToUtf8(settingsFile);
    // The app runs its helpers as separate processes (DR-49): a crash in capture or encoding ends only that helper,
    // and every recording gets a fresh media process. [Runtime] isolated_helpers=off runs them on threads of this
    // process instead, as an SDK client does; process tuning then keeps the settings' process and GPU scheduling
    // priority that the media helper would apply (DR-39).
    options.features = CE_FEATURE_GLOBAL_HOTKEYS | CE_FEATURE_DESKTOP_OVERLAY | CE_FEATURE_CRASH_HANDLER |
                       CE_FEATURE_WATCH_SETTINGS | CE_FEATURE_ISOLATED_HELPERS | CE_FEATURE_PROCESS_TUNING;
    const cengine::Status created = cengine::Runtime::create(options, runtime);
    if (!created) {
        frontendLog.Write(cengine::LogLevel::Error, std::string("[Controller] Failed to create the runtime: ") +
                                                        created.message());
        frontendLog.Close();
        tray->Remove();
        if (created.code() == CE_E_BUSY) {
            MessageBoxA(nullptr, "Capture Engine is already running.", "Error", MB_ICONERROR);
        } else if (created.code() == CE_E_PACKAGE) {
            // Before the runtime refused such a folder, the app ran with its settings silently at defaults.
            MessageBoxA(nullptr,
                        "Capture Engine cannot run from this folder: its path cannot be expressed in the Windows code "
                        "page and has no 8.3 short name. Install Capture Engine to a folder with Latin characters or "
                        "enable 8.3 names on that volume.",
                        "Capture Engine", MB_ICONERROR);
        }
        return 1;
    }
    frontendLog.Attach(runtime);
    g_ConsoleRuntime.store(runtime.raw());
    SetConsoleCtrlHandler(ControllerConsoleHandler, TRUE);

    // The server is created here but only starts on the first open (llm-wiki/webui.md, invariant 4.1), so a silent
    // start costs no port, no secrets and no thread.
    {
        ce::frontend::webui::WebUiControllerOptions webUiOptions;
        webUiOptions.runtime = runtime.raw();
        webUiOptions.settings_file = settingsFile;
        const char* version = ce_version_string();
        webUiOptions.app_version = version ? version : "";
        // The web UI speaks 0 = info, 1 = warning, 2 = error; the runtime log numbers them 3, 2 and 1. Passing the
        // value straight through dropped every info line (level 0 is not a CE_LOG_* value at all).
        webUiOptions.log = [](int32_t level, const std::string& line) {
            cengine::LogLevel mapped = cengine::LogLevel::Info;
            if (level >= 2)
                mapped = cengine::LogLevel::Error;
            else if (level == 1)
                mapped = cengine::LogLevel::Warning;
            FrontendLogSink().Write(mapped, line);
        };
        webUi = std::make_unique<ce::frontend::webui::WebUiController>(std::move(webUiOptions));
    }

    ce::frontend::AutoRecordScript autoRecord =
        cli.autoRecordRequested ? ce::frontend::AutoRecordScript(cli.autoRecord.delayMs, cli.autoRecord.durationMs)
                                : ce::frontend::AutoRecordScript();
    const HANDLE eventHandle = static_cast<HANDLE>(runtime.eventHandle());
    const auto showNotice = [&](const ce_event_t& event) {
        if (const auto notice = ce::frontend::DescribeRuntimeNotice(event)) {
            frontendLog.Write(notice->error ? cengine::LogLevel::Warning : cengine::LogLevel::Info,
                              "[Controller] " + notice->text);
            tray->ShowNotification("Capture Engine", notice->text.c_str());
        }
    };
    bool shutdownRequested = false;
    bool runtimeEnded = false;
    bool runtimeFailed = false;
    while (!runtimeEnded) {
        const DWORD waitMs = (std::min<DWORD>)(2000, autoRecord.WaitMs(GetTickCount64()));
        MsgWaitForMultipleObjectsEx(1, &eventHandle, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        for (;;) {
            cengine::Event event;
            if (!runtime.nextEvent(std::chrono::milliseconds(0), event))
                break;
            const ce_event_t* raw = event.raw();
            // The page acts on some of the same events (llm-wiki/webui.md, "Event stream"). This loop is the C API's
            // one event consumer, so the offer happens here: the controller keeps the ones a page acts on, as plain
            // data, for the server's own thread.
            if (webUi)
                webUi->PublishRuntimeEvent(*raw);
            switch (event.type()) {
                case CE_EVENT_RUNTIME_STATE: {
                    const int32_t state = raw->data.runtime.state;
                    autoRecord.OnRuntimeState(state, GetTickCount64());
                    if (state == CE_RUNTIME_READY) {
                        // Offered once startup is complete so the prompt cannot delay child spawning.
                        setup.OnReady(runtime);
                        if (!cli.launchCommand.empty()) {
                            frontendLog.Write(cengine::LogLevel::Info,
                                              "[Controller] Launching deferred game: " + cli.launchCommand);
                            const cengine::Status launched = runtime.launch(cli.launchCommand);
                            if (!launched)
                                frontendLog.Write(cengine::LogLevel::Error,
                                                  std::string("[Controller] Deferred game launch refused: ") +
                                                      launched.message());
                        }
                        if (cli.autoRecordRequested)
                            frontendLog.Write(cengine::LogLevel::Info,
                                              "[Controller] Auto-record enabled: delay=" +
                                                  std::to_string(cli.autoRecord.delayMs) + "ms, duration=" +
                                                  std::to_string(cli.autoRecord.durationMs) + "ms");
                        PrimeStartupCursor();
                        // Open the page only now: a request that arrived before READY is answered here, and an
                        // ordinary launch follows [UI] open_on_launch unless it was silent (invariant 4.1).
                        runtimeReady = true;
                        const bool silentLaunch = cli.silentToken || cli.autostartToken;
                        // An explicit click is always answered, even on a silent start: the user asked for it.
                        if (openUiWhenReady) {
                            openWebUi(lastOpenSource.c_str());
                            openUiWhenReady = false;
                        } else if (!silentLaunch && (cli.OpensUiOnLaunch() || cli.AllowsWake())) {
                            // An ordinary launch follows [UI] open_on_launch; --launch, --auto-record=, --config= and
                            // the other excluded rows never do, because their line has its own job to do.
                            if (cli.OpensUiOnLaunch() || ReadUiSetting(runtime.raw(), "open_on_launch", true))
                                openWebUi("launch");
                        }
                    } else if (state == CE_RUNTIME_STOPPED || state == CE_RUNTIME_FAILED) {
                        runtimeReady = false;
                        runtimeFailed = state == CE_RUNTIME_FAILED;
                        runtimeEnded = true;
                    }
                    break;
                }
                case CE_EVENT_RECORDING_STATE: {
                    const int32_t state = raw->data.recording.state;
                    const bool active = state == CE_RECORDING_STARTING || state == CE_RECORDING_LIVE;
                    // A replay buffer is not a recording: it buffers without an indicator, and the menu names it.
                    const int32_t mode = raw->data.recording.mode;
                    tray->SetActivity(!active                        ? ce::frontend::TrayActivity::Idle
                                      : mode == CE_MODE_REPLAY_BUFFER ? ce::frontend::TrayActivity::ReplayBuffer
                                      : mode == CE_MODE_STREAM        ? ce::frontend::TrayActivity::Streaming
                                                                      : ce::frontend::TrayActivity::Recording);
                    if (autoRecord.OnRecordingState(state, raw->data.recording.failure))
                        frontendLog.Write(cengine::LogLevel::Error,
                                          "[Controller] Auto-record disabled after a recording-integrity failure");
                    showNotice(*raw);  // only a recording that starts again after a crash has one
                    break;
                }
                case CE_EVENT_REPLAY_SAVED:
                case CE_EVENT_RECORDING_RECOVERED: {
                    // A saved or failed clip, a repaired recording: one wording for the log and the tray balloon
                    // (frontend/app/runtime_notice.h). The open page words its own toast from the structured event it
                    // was just handed (`replay`, `recording`), so one fact is one notification, not two.
                    showNotice(*raw);
                    break;
                }
                case CE_EVENT_HOTKEY_CAPTURED:
                    // The chord the Settings page's capture recorded reaches the page through the one publish above:
                    // FromRuntimeEvent reads CE_EVENT_HOTKEY_CAPTURED into the `hotkey` document (webui_events.h), so
                    // there is nothing left to send here. The runtime's own `[Hotkey] capture ended` line already says
                    // what was recorded, and the page writes the text into its row's draft.
                    break;
                case CE_EVENT_COMMAND_COMPLETED:
                    (void)setup.Completed(runtime, event.request(), event.status().code(), raw->message);
                    autoRecord.OnCommandCompleted(event.request(), event.status().code());
                    break;
                default:
                    break;
            }
        }

        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == ce::frontend::kOfferAnswerMessage && !msg.hwnd) {
                setup.OfferAnswered(runtime, static_cast<ce::frontend::OfferAnswer>(msg.wParam));
                continue;
            }
            if (msg.message == WM_QUIT) {
                quitRequested = true;
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Like the controller loop it replaces: a toggle whenever the script is due, one stop, then quit.
        const AutoRecordStep step = autoRecord.Poll(GetTickCount64());
        if (step == AutoRecordStep::ToggleRecording) {
            frontendLog.Write(cengine::LogLevel::Info,
                              autoRecord.RecordingRequested() ? "[Controller] Auto-record: stopping recording..."
                                                              : "[Controller] Auto-record: starting recording...");
            ce_request_t request = 0;
            if (runtime.toggleRecording(cengine::Mode::Video, "auto-record", &request))
                autoRecord.OnToggleIssued(request);
            else
                autoRecord.OnToggleRejected();
        } else if (step == AutoRecordStep::RequestShutdown) {
            quitRequested = true;  // exit after auto-record completes
        }

        if (quitRequested && !shutdownRequested) {
            shutdownRequested = true;
            // The tray blinks while the engine stops the helpers; this loop keeps pumping its timer.
            tray->StartShutdownAnimation();
            (void)runtime.requestShutdown();
        }
    }

    g_ConsoleRuntime.store(nullptr);
    // The server goes first: its routes hold the runtime handle, and a page must not ask a dying runtime anything.
    if (webUi) {
        webUi->Stop();
        webUi.reset();
    }
    tray->StartShutdownAnimation();
    frontendLog.Write(cengine::LogLevel::Info, "[Controller] Exiting");
    frontendLog.Close();
    const cengine::Status destroyed = runtime.destroy();
    if (!destroyed)
        frontendLog.Write(cengine::LogLevel::Error,
                          std::string("[Controller] Runtime destroy failed: ") + destroyed.message());
    tray->Remove();
    tray.reset();
    return runtimeFailed ? 1 : 0;
}
