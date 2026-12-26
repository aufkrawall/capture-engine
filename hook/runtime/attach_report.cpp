#include "attach_report.h"

#include <atomic>
#include <functional>

#include "common/logging/log_meter.h"
#include "hook/hooking/iat_hook.h"
#include "hook/runtime/hook_common.h"

namespace ce::attach_report {
namespace {

// D3D12Core.dll is only there once a Direct3D 12 device has been asked for, d3dim700.dll with Direct3D 7.
constexpr const char* kGraphicsModules[] = {"ddraw.dll",    "d3dim700.dll",  "d3d8.dll", "d3d9.dll",
                                            "d3d10.dll",    "d3d10_1.dll",   "d3d11.dll", "d3d12.dll",
                                            "D3D12Core.dll", "dxgi.dll",     "opengl32.dll", "vulkan-1.dll"};

// More launches than this say nothing new about how the game draws.
constexpr int kMaxLaunchLines = 12;

}  // namespace

std::string Describe(const std::vector<GraphicsModule>& modules) {
    std::string text;
    for (const GraphicsModule& module : modules) {
        std::string_view name = module.name;
        name.remove_suffix(4);  // .dll
        if (!text.empty())
            text += ' ';
        text.append(name).append(module.fromWindows ? "=windows" : "=game");
    }
    return text.empty() ? std::string("none") : text;
}

void LogGraphicsModules() {
    std::vector<GraphicsModule> found;
    for (const char* name : kGraphicsModules) {
        const HMODULE module = GetModuleHandleA(name);
        wchar_t path[MAX_PATH] = {};
        if (module && GetModuleFileNameW(module, path, MAX_PATH) != 0)
            found.push_back({name, IATHook::IsWindowsSystemModulePath(path)});
    }
    HookLogImportant("[GraphicsAPI] loaded at attach: %s", Describe(found).c_str());
}

void NoteChildLaunch(std::string_view fileName, DWORD processId) {
    static log_meter::KeyedOnce<kMaxLaunchLines> s_seen;
    static std::atomic<int> s_lines{0};
    if (fileName.empty() || !s_seen.FirstTime(std::hash<std::string_view>{}(fileName)) ||
        s_lines.fetch_add(1, std::memory_order_relaxed) >= kMaxLaunchLines)
        return;
    HookLogImportant("[ChildInject] The game started %.*s (pid=%lu), which is no target of its own",
                     static_cast<int>(fileName.size()), fileName.data(), static_cast<unsigned long>(processId));
}

}  // namespace ce::attach_report
