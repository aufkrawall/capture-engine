#include "main_internal.h"

#include "frontend/app/frontend_main.h"
#include "common/platform/path_utils.h"
#include "common/platform/secure_dll_loading.h"
#include "captureengine/elevation/startup_control.h"
#include "role_host.h"

#include <filesystem>
#include <iterator>

// Main entry point. Every helper launch (setup actions, workers, the sensors bridge, the dump helper and the --mode=
// roles) goes through the shared role-host dispatcher; what is left is the app.
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    // The FFmpeg runtime lives in the package's ffmpeg folder, and every FFmpeg import this executable makes is
    // delay-loaded (tools/build/build_project.py) so that this registration can happen first: a delay-loaded import
    // resolves against the process's search directories, and a subfolder is not one of them until it is added. It has
    // to be here rather than beside one caller, because the roles that reach FFmpeg are different ones - the AVIF
    // writer in the app, and the desktop-user agent's probe, segmenter and thumbnail scaler in the agent process.
    {
        // Grown rather than capped at MAX_PATH: a longer path makes GetModuleFileNameW answer its own buffer size
        // with no terminator, and a truncated folder fails to register - which would leave a deep install with no
        // FFmpeg runtime at all, on every role that reaches it.
        std::wstring modulePath(MAX_PATH, wchar_t(0));
        for (;;) {
            const DWORD length = GetModuleFileNameW(nullptr, modulePath.data(), static_cast<DWORD>(modulePath.size()));
            if (length == 0) {
                modulePath.clear();
                break;
            }
            if (length < modulePath.size()) {
                modulePath.resize(length);
                break;
            }
            modulePath.resize(modulePath.size() * 2);
        }
        if (!modulePath.empty()) {
            // Best effort by design: a role that never touches FFmpeg works without this, and one that does answers
            // its own refusal when a load fails, which is a sentence a page can show.
            (void)ce::security::EnsureSecureDllSearchDirectory(std::filesystem::path(modulePath).parent_path() /
                                                               L"ffmpeg");
        }
    }

    if (const std::optional<int> helperResult = ce::role_host::TryRun(lpCmdLine))
        return *helperResult;

    if (HasExactCommandLineArgument(L"--ce-service-integration"))
        return static_cast<int>(ce::startup::RunElevationIntegration());
    if (HasExactCommandLineArgument(L"--ce-service-fixture"))
        return static_cast<int>(ce::startup::RunElevationFixture(HasExactCommandLineArgument(L"--ce-fixture-wait")));
    // The desktop-user agent (llm-wiki/webui.md, invariant 3): the process the tray starts as the person at the
    // desktop, so a file the page reads is read with that person's rights and never with an elevated tray's. Its
    // command line names the tray's pipe, the per-launch nonce and the tray's pid; the agent itself validates all
    // three, which is why this dispatch is one exact token and nothing else.
    if (HasExactCommandLineArgument(L"--ce-webui-agent"))
        return RunWebUiAgent();

    // The app (llm-wiki/library/05) drives the runtime only through its C API. Settings, the session directory,
    // logging, crash handling and the one-runtime-per-session claim belong to the runtime it creates, so nothing
    // below runs in this process.
    // A second launch with an ordinary command line wakes the running instance and exits 0, before the elevation
    // bootstrap can raise a prompt (llm-wiki/webui.md, invariant 4.1/4.3).
    if (TryWakeRunningFrontendFromLaunch())
        return 0;

    const bool informational =
        HasExactCommandLineArgument(L"--list-monitors") || HasExactCommandLineArgument(L"--license");
    if (const auto startupResult = ce::startup::Bootstrap(!informational))
        return *startupResult;
    if (HasExactCommandLineArgument(L"--list-monitors"))
        return ce::monitor_selection::WriteMonitorListToStandardOutput();
    return FrontendMain(hInstance);
}
