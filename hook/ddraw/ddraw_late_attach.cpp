#include "ddraw_late_attach.h"

#include "ddraw_hook_internal.h"

#include "hook/hooking/iat_hook.h"
#include "hook/hooking/iat_import_table.h"

#include <atomic>
#include <cstring>

namespace ce::ddraw_late_attach {
namespace {

std::atomic<bool> g_attachedLate{false};
std::atomic<bool> g_usesWrapper{false};

// Whether the program itself imports from `moduleName`; `functionPrefix` narrows it to one family of functions.
bool ProgramImports(const char* moduleName, const char* functionPrefix) {
    auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0 || directory.Size == 0)
        return false;
    bool found = false;
    IATHook::detail::ForEachImportOf(
        base, nt->OptionalHeader.SizeOfImage, directory.VirtualAddress, directory.Size, moduleName,
        [&](IATHook::detail::ImportNameKind, const char* name, IMAGE_THUNK_DATA*) {
            found = found || !functionPrefix ||
                    (name && std::strncmp(name, functionPrefix, std::strlen(functionPrefix)) == 0);
        },
        nullptr);
    return found;
}

}  // namespace

Facts GatherFacts(void* ddrawModule, bool higherLevelDevice, bool directDrawObserved, bool hadWindow) {
    Facts facts;
    facts.higherLevelDevice = higherLevelDevice;
    facts.higherLevelModule = GetModuleHandleA("d3d9.dll") != nullptr || GetModuleHandleA("d3d8.dll") != nullptr;
    facts.directDrawObserved = directDrawObserved;
    facts.hadWindow = hadWindow;
    facts.programImportsDirectDraw = ProgramImports("ddraw.dll", "DirectDrawCreate");
    facts.programImportsHigherLevel = ProgramImports("d3d9.dll", nullptr) || ProgramImports("d3d8.dll", nullptr);
    wchar_t path[MAX_PATH] = {};
    facts.systemRuntime = GetModuleFileNameW(static_cast<HMODULE>(ddrawModule), path, MAX_PATH) != 0 &&
                          IATHook::IsWindowsSystemModulePath(path);
    facts.legacyD3DLoaded =
        GetModuleHandleA("d3dim700.dll") != nullptr || GetModuleHandleA("d3dim.dll") != nullptr;
    return facts;
}

void Remember(const Facts& facts, Bootstrap choice) {
    g_usesWrapper.store(!facts.systemRuntime, std::memory_order_release);
    g_attachedLate.store(choice == Bootstrap::Probe, std::memory_order_release);
}

bool AttachedLate() {
    return g_attachedLate.load(std::memory_order_acquire);
}

bool UsesWrapper() {
    return g_usesWrapper.load(std::memory_order_acquire);
}

void ProbeOnCurrentThread(const char* reason) {
    if (ddraw_hook_g_HooksInitialized)
        return;
    const DirectDrawBootstrapScope bootstrapScope;
    const LegacyD3DInternalScope internalScope;
    if (!ddraw_hook_oDirectDrawCreateEx) {
        HookLogImportant("DDraw: Late attach (%s) has no DirectDrawCreateEx to call", reason);
        return;
    }
    IDirectDraw7* ddraw7 = nullptr;
    HRESULT hr = ddraw_hook_oDirectDrawCreateEx(nullptr, reinterpret_cast<void**>(&ddraw7), IID_IDirectDraw7, nullptr);
    if (FAILED(hr) || !ddraw7) {
        HookLogImportant("DDraw: Late attach (%s) could not create a DirectDraw object (hr=0x%08lx)", reason, hr);
        return;
    }
    InstallDirectDrawHooksForInstance(ddraw7, reason);

    // Every surface of a runtime shares its tables, so any one of them leads to the game's Flip. Windows' DirectDraw
    // keeps an object's cooperative level to itself, so CE may make a small one there. A wrapper may keep one level for
    // the whole process, and changing that would take the game out of full screen: it is only asked for a surface it
    // already has. Without an answer the game's own next surface leads there, since CreateSurface is hooked now.
    IDirectDrawSurface7* surface = nullptr;
    if (UsesWrapper()) {
        hr = ddraw7->GetGDISurface(&surface);
    } else {
        ddraw7->SetCooperativeLevel(nullptr, DDSCL_NORMAL);
        DDSURFACEDESC2 desc = {};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
        desc.dwWidth = 8;
        desc.dwHeight = 8;
        desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
        hr = ddraw7->CreateSurface(&desc, &surface, nullptr);
    }
    const bool haveSurface = SUCCEEDED(hr) && surface;
    if (haveSurface) {
        InstallSurfaceHooksForSurface(surface, reason);
        surface->Release();
    }
    ddraw7->Release();
    ddraw_hook_g_HooksInitialized = true;
    HookLogImportant("DDraw: Late attach (%s): DirectDraw calls are hooked; %s", reason,
                     haveSurface ? "so are the surfaces" : "the surfaces follow with the next one the game creates");
}

}  // namespace ce::ddraw_late_attach
