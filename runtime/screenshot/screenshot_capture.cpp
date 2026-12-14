#include "screenshot_capture.h"

#include <windows.h>

#include <iterator>
#include <utility>

#include "captureengine/media/screenshot.h"
#include "common/ipc/shared_defs.h"
#include "common/platform/process_identity.h"

namespace ce::runtime {
namespace {

uint32_t QueryActiveHookedPid() {
    HANDLE discovery = OpenFileMappingW(FILE_MAP_READ, FALSE, SHARED_MEM_DISCOVERY);
    if (!discovery)
        return 0;
    auto* discoveryInfo =
        static_cast<DiscoveryInfo*>(MapViewOfFile(discovery, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo)));
    uint32_t injectPid = 0;
    if (discoveryInfo) {
        if (ValidateDiscoveryInfo(discoveryInfo))
            injectPid = discoveryInfo->GetInjectPid();
        UnmapViewOfFile(discoveryInfo);
    }
    CloseHandle(discovery);
    if (injectPid == 0)
        return 0;

    wchar_t sharedName[64]{};
    GenerateSharedMemName(sharedName, std::size(sharedName), injectPid);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, sharedName);
    if (!mapping)
        return 0;
    auto* shared = static_cast<SharedMemoryLayout*>(
        MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(SharedMemoryLayout)));
    uint32_t sourcePid = 0;
    if (shared) {
        if (ValidateSharedMemory(shared) && shared->GetVersion() == SHARED_MEMORY_VERSION)
            sourcePid = shared->GetSourcePid();
        UnmapViewOfFile(shared);
    }
    CloseHandle(mapping);
    return sourcePid;
}

}  // namespace

ScreenshotCapture CaptureDesktopScreenshot(const std::string& directory, const std::string& colorSpace,
                                           const std::string& captureMethod) {
    ScreenshotResult result = TakeScreenshot(directory, colorSpace, captureMethod);
    return {result.saved, std::move(result.paths), result.colorUnverified};
}

ScreenshotTargetIdentities QueryScreenshotTargetIdentities() {
    ScreenshotTargetIdentities out;
    if (HWND fg = GetForegroundWindow()) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid != 0) {
            const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(fgPid);
            out.foregroundName = identity.imageName;
            out.foregroundPath = identity.imagePath;
        }
    }
    if (const uint32_t hookedPid = QueryActiveHookedPid(); hookedPid != 0) {
        const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(hookedPid);
        out.hookedName = identity.imageName;
        out.hookedPath = identity.imagePath;
    }
    return out;
}

}  // namespace ce::runtime
