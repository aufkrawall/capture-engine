#include "dx11_hook_internal.h"

#include "common/logging/log_meter.h"
#include "hook/hooking/module_pin.h"
#include "hook/hooking/inline_hook_policy.h"
#include "hook/present/vulkan_renderer_policy.h"
#include "hook/runtime/api_translator_modules.h"
#include "hook/wrappers/wrapper_hooks.h"

// Global Deferred Release Queue for D3D11 resources
// Prevents render thread stalls during resource destruction
ce::DeferredReleaseQueue g_DeferredRelease;

namespace {
class ScopedInternalDXGISwapchainProbe {
public:
    ScopedInternalDXGISwapchainProbe() {
        DX12_BeginInternalDXGISwapchainProbe();
    }
    ~ScopedInternalDXGISwapchainProbe() {
        DX12_EndInternalDXGISwapchainProbe();
    }
};

// Read the first two bytes of a create function's entry so the caller can tell
// whether an entry patch has to be bypassed.
//
// The address does not necessarily belong to the module this Init pinned:
// oD3D11CreateDeviceAndSwapChain is shared with wrapper_hooks.cpp, and a
// loader-injected proxy (ReShade, OptiScaler, Special K) can own the entry CE
// ends up inspecting. Pin whatever image owns it, then refuse the probe outright
// when the bytes are not readable executable memory - dereferencing a code
// pointer whose owner CE never resolved is what faulted on the unmapped
// d3d11!D3D11CreateDeviceAndSwapChain in the Witcher 3 sessions.
bool TryReadCreateEntryBytes(const void* entry, uint8_t* entryBytesOut, const char* what) {
    if (!entry)
        return false;
    ce::module_pin::PinOwnerOfAddress(entry);
    if (!ce::module_pin::IsReadableCode(entry, 2)) {
        HookLogImportant(
            "DX11: %s entry at %p is not readable executable memory - skipping the entry-patch bypass probe", what,
            entry);
        return false;
    }
    memcpy(entryBytesOut, entry, 2);
    return true;
}
}  // namespace

thread_local unsigned g_D3D11InternalIdentityProbeDepth = 0;

void DX11Hook_BeginInternalIdentityProbe() {
    ++g_D3D11InternalIdentityProbeDepth;
}

void DX11Hook_EndInternalIdentityProbe() {
    if (g_D3D11InternalIdentityProbeDepth != 0)
        --g_D3D11InternalIdentityProbeDepth;
}

void DX10Hook_RegisterDeviceIdentity(ID3D10Device* device, bool is10_1, const char* evidence) {
    if (!device)
        return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(dx11_hook_g_GraphicsApiIdentityMutex);
        const auto it = dx11_hook_g_D3D10DeviceIdentities.find(device);
        changed = it == dx11_hook_g_D3D10DeviceIdentities.end() || it->second != is10_1;
        dx11_hook_g_D3D10DeviceIdentities[device] = is10_1;
    }
    if (changed) {
        HookLogImportant("[GraphicsAPI] D3D10 device identity device=%p api=%s evidence=%s", device,
                         is10_1 ? "DX10.1" : "DX10", evidence ? evidence : "unknown");
    }
}

void DX10Hook_RegisterSwapChainIdentity(IDXGISwapChain* swapChain, bool is10_1, const char* evidence) {
    if (!swapChain)
        return;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(dx11_hook_g_GraphicsApiIdentityMutex);
        const auto it = dx11_hook_g_D3D10SwapChainIdentities.find(swapChain);
        changed = it == dx11_hook_g_D3D10SwapChainIdentities.end() || it->second != is10_1;
        dx11_hook_g_D3D10SwapChainIdentities[swapChain] = is10_1;
    }
    if (changed) {
        HookLogImportant("[GraphicsAPI] D3D10 swapchain identity swapChain=%p api=%s evidence=%s", swapChain,
                         is10_1 ? "DX10.1" : "DX10", evidence ? evidence : "unknown");
    }
}

void DX11Hook_RegisterDeviceIdentity(ID3D11Device* device, const char* evidence, bool newDevice) {
    if (!device)
        return;
    // Report the device so the implementation fact is known before the first frame: the limiter
    // defers NvAPI resolution until a device names itself, and a native D3D11 game must not wait
    // for the first framed Apply() to be recognised.
    //
    // Reporting is all this path may do. Every device the process creates passes here, a game
    // routinely creates short-lived side devices next to the one it presents on - a feature probe,
    // a decoder, a second adapter - and the limiter holds no reference to what it is given, so
    // taking the device over here would make the last one created the device NvAPI paces and hand
    // a device the game already released to NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep. The pacing
    // device is the one the limiter stage supplies on every present that reaches it -
    // DXGIShared::ApplyFpsLimiterStage (hook/present/dxgi_limiter_stage.cpp), which resolves it from
    // the swapchain that is presenting - and never from this creation path.
    g_ReflexLimiter.ProbeDeviceImplementation(device);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(dx11_hook_g_GraphicsApiIdentityMutex);
        if (newDevice) {
            unsigned previous = 0;
            changed = !dx11_hook_g_D3D11MinorUse.TryGet(device, &previous) || previous != 0;
            dx11_hook_g_D3D11MinorUse.Set(device, 0u);
        } else {
            changed = dx11_hook_g_D3D11MinorUse.Ensure(device, 0u);
        }
    }
    if (changed) {
        HookLogImportant("[GraphicsAPI] D3D11 device identity device=%p api=DX11 evidence=%s", device,
                         evidence ? evidence : "unknown");
    }
}

namespace {
std::atomic<unsigned> g_HighestApplicationD3D11Minor{0};

ce::graphics_api_identity::ApiEvidenceCaller ClassifyD3D11ApiEvidenceCaller(const void* caller, const void* runtimeCode,
                                                                            char* callerPath, size_t callerPathSize) {
    static const std::string s_windowsDirectory = [] {
        char directory[MAX_PATH] = {};
        const UINT length = GetWindowsDirectoryA(directory, MAX_PATH);
        return length > 0 && length < MAX_PATH ? std::string(directory) : std::string();
    }();
    HMODULE callerModule = nullptr;
    const bool resolved =
        ce::overlay_compat::TryGetModulePathFromCodeAddress(caller, callerPath, callerPathSize, &callerModule) &&
        callerModule;
    HMODULE runtimeModule = nullptr;
    if (resolved && runtimeCode)
        ce::overlay_compat::TryGetModulePathFromCodeAddress(runtimeCode, nullptr, 0, &runtimeModule);
    const bool hasPath = resolved && callerPath[0] != '\0';
    return ce::graphics_api_identity::ClassifyApiEvidenceCaller(
        resolved, hasPath && ce::overlay_compat::detail::ContainsInsensitive(callerPath, "capture_hook"),
        runtimeModule && runtimeModule == callerModule, ce::api_translator::IsDxupModuleHandle(callerModule),
        hasPath && ce::graphics_api_identity::IsPathUnderDirectory(callerPath, s_windowsDirectory.c_str()),
        hasPath && ce::overlay_compat::IsThirdPartyOverlayModulePath(callerPath));
}
}  // namespace

unsigned DX11Hook_HighestApplicationMinor() {
    return (std::min)(4u, g_HighestApplicationD3D11Minor.load(std::memory_order_relaxed));
}

void DX11Hook_ReportApiUse(ID3D11Device* device, unsigned minorVersion, const char* evidence, const void* caller,
                           const void* runtimeCode) {
    if (!device || minorVersion == 0)
        return;
    char callerPath[MAX_PATH] = {};
    const auto callerClass = ClassifyD3D11ApiEvidenceCaller(caller, runtimeCode, callerPath, sizeof(callerPath));
    if (callerClass != ce::graphics_api_identity::ApiEvidenceCaller::kApplication) {
        static ce::log_meter::ChangeGate s_ignoredLog;
        const char* base = std::strrchr(callerPath, '\\');
        base = base ? base + 1 : callerPath;
        if (const auto verdict = s_ignoredLog.Observe(ce::log_meter::FieldKey(
                device, minorVersion, static_cast<int>(callerClass), caller))) {
            HookLog("[GraphicsAPI] D3D11.%u use ignored device=%p evidence=%s caller=%s (%s)%s", minorVersion, device,
                    evidence ? evidence : "unknown", ce::graphics_api_identity::ApiEvidenceCallerName(callerClass),
                    *base ? base : "?", ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return;
    }
    unsigned seen = g_HighestApplicationD3D11Minor.load(std::memory_order_relaxed);
    while (seen < minorVersion && !g_HighestApplicationD3D11Minor.compare_exchange_weak(seen, minorVersion)) {
    }
    unsigned previous = 0;
    unsigned updated = 0;
    {
        std::lock_guard<std::mutex> lock(dx11_hook_g_GraphicsApiIdentityMutex);
        dx11_hook_g_D3D11MinorUse.TryGet(device, &previous);
        updated = ce::graphics_api_identity::MergeD3D11Minor(previous, minorVersion);
        dx11_hook_g_D3D11MinorUse.Set(device, updated);
    }
    if (updated != previous) {
        const std::string label = ce::graphics_api_identity::D3D11Label(updated, false);
        const char* base = std::strrchr(callerPath, '\\');
        base = base ? base + 1 : callerPath;
        HookLogImportant("[GraphicsAPI] D3D11 API use device=%p api=%s evidence=%s caller=%s", device, label.c_str(),
                         evidence ? evidence : "unknown", *base ? base : "?");
    }
}

static std::atomic<int> g_DiagSamplerAFApplied{0};

static std::atomic<int> g_DiagSamplerMipBiasApplied{0};

static std::atomic<int> g_DiagSamplerMipOverride{0};

static void ClearDeferredAFBootstraps11() {
    std::lock_guard<std::mutex> lock(dx11_hook_g_DeferredAFBootstrapMutex);
    dx11_hook_g_DeferredAFBootstrappedContexts.clear();
}

static thread_local uint32_t g_WrapperContextForwardDepth11 = 0;

static thread_local uint32_t g_WrapperSamplerForwardDepth = 0;

void DX11Hook_BeginWrapperContextForwarding() {
    ++g_WrapperContextForwardDepth11;
}

void DX11Hook_EndWrapperContextForwarding() {
    if (g_WrapperContextForwardDepth11 != 0) {
        --g_WrapperContextForwardDepth11;
    }
}

bool DX11Hook_IsWrapperContextForwarding() {
    return g_WrapperContextForwardDepth11 != 0;
}

void DX11Hook_BeginWrapperSamplerForwarding() {
    ++g_WrapperSamplerForwardDepth;
}

void DX11Hook_EndWrapperSamplerForwarding() {
    if (g_WrapperSamplerForwardDepth != 0)
        --g_WrapperSamplerForwardDepth;
}

bool DX11Hook_IsWrapperSamplerForwarding() {
    return g_WrapperSamplerForwardDepth != 0;
}

static void AdvanceSamplerPolicyEpoch11() {
    std::unique_lock<std::shared_mutex> lock(dx11_hook_g_SamplerCacheMutex11);
    AdvanceSamplerPolicyEpoch11Unlocked();
}

bool DX11Hook_ApplySamplerOverrides(D3D11_SAMPLER_DESC& desc, const GraphicsConfig& gfx,
                                    bool allowAnisotropicOverride) {
    bool modified = false;

    if (desc.MaxLOD <= 0.0f || desc.MinLOD >= desc.MaxLOD ||
        ce::sampler_override::IsD3D11ComparisonFilter(desc.Filter) ||
        ce::sampler_override::IsD3D11ReductionFilter(desc.Filter) || desc.AddressU == D3D11_TEXTURE_ADDRESS_BORDER ||
        desc.AddressV == D3D11_TEXTURE_ADDRESS_BORDER || desc.AddressW == D3D11_TEXTURE_ADDRESS_BORDER) {
        return false;
    }
    if (gfx.samplerOverrideMode != "aggressive") {
        if (D3D11_DECODE_MIN_FILTER(desc.Filter) != D3D11_FILTER_TYPE_LINEAR ||
            D3D11_DECODE_MAG_FILTER(desc.Filter) != D3D11_FILTER_TYPE_LINEAR) {
            return false;
        }
    }

    const std::string& af = gfx.anisotropicFiltering;
    if (af != "default" && !af.empty()) {
        if (af == "off") {
            if (ce::sampler_override::IsD3D11AnisotropicFilter(desc.Filter)) {
                desc.Filter = ce::sampler_override::IsD3D11ComparisonFilter(desc.Filter)
                                  ? D3D11_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR
                                  : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                desc.MaxAnisotropy = 1;
                modified = true;
                HookLogImportant("DX11: AF override OFF Filter=0x%X->0x%X Aniso=%u->1", desc.Filter, desc.Filter,
                                 desc.MaxAnisotropy);
            }
        } else if (allowAnisotropicOverride) {
            const UINT maxAniso = ce::sampler_override::GetConfiguredMaxAnisotropy(gfx);
            const D3D11_FILTER newFilter = ce::sampler_override::GetForcedAnisotropicFilter(desc.Filter);
            if (desc.Filter != newFilter || desc.MaxAnisotropy != maxAniso) {
                const D3D11_FILTER origFilter = desc.Filter;
                const UINT origAniso = desc.MaxAnisotropy;
                desc.Filter = newFilter;
                desc.MaxAnisotropy = maxAniso;
                modified = true;
                int idx = g_DiagSamplerAFApplied.fetch_add(1, std::memory_order_relaxed);
                if (idx < 48) {
                    HookLogImportant("DX11: AF override ON Filter=0x%X->0x%X Aniso=%u->%u (#%d)", origFilter,
                                     desc.Filter, origAniso, desc.MaxAnisotropy, idx + 1);
                }
            }
        }
    }

    const std::string& mip = gfx.mipMapping;
    const bool isAniso = ce::sampler_override::IsD3D11AnisotropicFilter(desc.Filter);
    if (mip != "default" && !isAniso) {
        if (mip == "trilinear") {
            if (desc.Filter != D3D11_FILTER_MIN_MAG_MIP_LINEAR) {
                desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                modified = true;
                int idx = g_DiagSamplerMipOverride.fetch_add(1, std::memory_order_relaxed);
                if (idx < 12) {
                    HookLogImportant("DX11: Mip override trilinear applied (#%d)", idx + 1);
                }
            }
        } else if (mip == "bilinear") {
            if (desc.Filter != D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT) {
                desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
                modified = true;
                int idx = g_DiagSamplerMipOverride.fetch_add(1, std::memory_order_relaxed);
                if (idx < 12) {
                    HookLogImportant("DX11: Mip override bilinear applied (#%d)", idx + 1);
                }
            }
        }
    }

    float userBiasVal = 0.0f;
    const bool userBiasActive = TryParseConfiguredMipBias(gfx, userBiasVal);
    const float originalBias = desc.MipLODBias;
    desc.MipLODBias = ApplyConfiguredMipBias(gfx, originalBias);
    if (desc.MipLODBias != originalBias) {
        modified = true;
        int idx = g_DiagSamplerMipBiasApplied.fetch_add(1, std::memory_order_relaxed);
        if (idx < 24) {
            HookLogImportant("DX11: Mip bias override Bias=%.2f->%.2f (#%d)", originalBias, desc.MipLODBias, idx + 1);
        }
    }

    if (gfx.sgssaa && !gfx.disableAutoMipBias && !gfx.forceMipBiasClamp) {
        float sgBias = 0.0f;
        if (GetSGSSAABias(gfx.sgssaa, gfx.msaaSamples.c_str(), sgBias)) {
            desc.MipLODBias += sgBias;
            modified = true;
            HookLogImportant("DX11: SGSSAA bias applied (%.2f, total=%.2f)", sgBias, desc.MipLODBias);
        }
    }

    if (userBiasActive && userBiasVal < 0.0f && !gfx.sgssaa && IsUnityProcess() && !gfx.forceMipBiasClamp) {
        if (desc.MipLODBias < -0.5f) {
            desc.MipLODBias = -0.5f;
            modified = true;
            HookLogImportant("DX11: Unity mip bias clamp -0.5 applied");
        }
    }

    const float finalizedBias = FinalizeMipBias(gfx, desc.MipLODBias);
    if (finalizedBias != desc.MipLODBias) {
        static std::atomic<int> s_finalizedLogCount{0};
        const int logIndex = s_finalizedLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logIndex < 24) {
            HookLogImportant("DX11: Finalized mip bias %.2f->%.2f limits=%s..%s (#%d)", desc.MipLODBias,
                             finalizedBias, gfx.mipBiasMin.c_str(), gfx.mipBiasMax.c_str(), logIndex + 1);
        }
        desc.MipLODBias = finalizedBias;
        modified = true;
    }

    return modified;
}

void DX11Hook::Init() {
    HookLog("DX11Hook::Init()");

    // CRITICAL FIX: Check if Vulkan actually owns rendering before installing
    // D3D11 hooks.  Vulkan games using WSI-to-DXGI mapping can freeze if we
    // hook D3D11/DXGI.  The decision is evidence-based and shared with
    // CheckAndInstallHooks: mere vulkan-1.dll presence in a D3D process must
    // not suppress the D3D11 hooks.
    if (DXGIShared::IsVulkanActive()) {
        HookLog(
            "DX11: Vulkan active (evidence-based), SKIPPING D3D11 hook "
            "installation");
        return;
    }

    // Pinned: everything below resolves, inline-patches and calls into this
    // image, and the patch plus the saved originals are never withdrawn, so the
    // module must not be able to unload underneath them. CheckAndInstallHooks
    // already pinned it before committing; this keeps the invariant local to the
    // code that depends on it (see common/module_pin.h).
    HMODULE hD3D11 = ce::module_pin::PinByName("d3d11.dll");
    if (hD3D11) {
        // Initialize IAT hooks now that d3d11.dll is loaded
        // This may have been called before d3d11.dll was loaded at startup
        IATHook::InitializeD3D11Hooks();

        // Keep the supplemental creation detour for existing imports and dynamic lookups.
        CustomHook::Initialize();
        void* pTarget = (void*)GetProcAddress(hD3D11, "D3D11CreateDeviceAndSwapChain");
        if (pTarget) {
            // HookExport reports the previous import target, which can be CE's wrapper.
            // The detour forwards to the resolved export. The wrapper's own forward target
            // belongs to IATHook and must stay callable by importers loaded later.
            dx11_hook_s_oRealD3D11CreateDeviceAndSwapChain = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(pTarget);
            const auto status = CustomHook::HookExport(
                "d3d11.dll", "D3D11CreateDeviceAndSwapChain", (void*)DetourD3D11CreateDeviceAndSwapChain, nullptr);
            HookLog("DX11: D3D11CreateDeviceAndSwapChain detour registration=%s runtimeEntry=%p wrapperForward=%p",
                    status == CustomHook::Status::Success ? "ok" : "failed", pTarget,
                    reinterpret_cast<void*>(oD3D11CreateDeviceAndSwapChain));
        } else {
            HookLog("DX11: Failed to get D3D11CreateDeviceAndSwapChain address!");
        }
    }

    // 2. Hook D3D10 entry points
    // D3D10 hooking is handled by IAT in iat_hook.cpp / wrapper_hooks.cpp
    HMODULE hD3D10 = ce::module_pin::PinByName("d3d10.dll");
    if (hD3D10) {
        HookLog("DX11: D3D10 hooks should be active via IAT.");
    }

    // 3. Hook DXGI Factory entry points
    // DXGI Factory hooking is handled by IAT.
    HMODULE hDXGI = GetModuleHandleA("dxgi.dll");
    if (hDXGI) {
        HookLog("DX11: DXGI hooks should be active via IAT.");
    }

    const bool fgRuntimeLoaded =
        GetModuleHandleA("sl.interposer.dll") != nullptr ||
        GetModuleHandleA("sl.dlss_g.dll") != nullptr ||
        GetModuleHandleA("amd_fidelityfx_framegeneration_dx12.dll") != nullptr ||
        GetModuleHandleA("amdxcffx64.dll") != nullptr ||
        GetModuleHandleA("libxess_fg.dll") != nullptr;
    const bool nonSystemDxgiProxyLoaded = hDXGI != nullptr && hDXGI != DXGIShared::GetSystemDXGIModuleHandle();
    const bool d3d12DllPresent = GetModuleHandleA("d3d12.dll") != nullptr;
    const bool d3d11Or10DeviceCreated = WasD3D11Or10DeviceCreated();
    if (!ce::vulkan_renderer_policy::ShouldRunD3D11TempSwapchainProbe(
            fgRuntimeLoaded, nonSystemDxgiProxyLoaded, d3d12DllPresent, d3d11Or10DeviceCreated)) {
        HookLogImportant(
            "DX11: Skipping synthetic WARP temp swapchain probe (fgRuntime=%d proxyDxgi=%d d3d12Dll=%d "
            "d3d11Device=%d) — passive D3D11/D3D10 IAT/export hooks remain active without entering "
            "foreign DXGI/FG interposers",
            fgRuntimeLoaded ? 1 : 0, nonSystemDxgiProxyLoaded ? 1 : 0, d3d12DllPresent ? 1 : 0,
            d3d11Or10DeviceCreated ? 1 : 0);
        return;
    }

    // 4. Scan for EXISTING swapchains (late injection scenario)
    // If the game already created the device/swapchain before we injected,
    // we need to hook the vtable of an EXISTING swapchain.
    // We do this by creating a temporary swapchain using the hooked factory,
    // which will also trigger our InstallVTableHooks.
    //
    // The temp devices below are WARP and never fall back to hardware, the same
    // rule as the DX12 temp-swapchain bootstrap. CE runs this on its hook thread,
    // usually while the game is creating its own device, and a hardware device
    // here re-enters vendor UMD initialization concurrently with the game's. With
    // NVIDIA Smooth Motion that init Detours dxgi!CreateSwapChainForHwnd and
    // breaks into int 3 when a second thread's transaction collides (Witcher 3
    // DX12, session 20261001_032227: the game thread inside D3D12CreateDevice,
    // CE's thread here, DetourTransactionCommit = ERROR_INVALID_OPERATION). Every
    // vtable harvested below belongs to d3d11/d3d10/dxgi, not to the driver, so
    // WARP yields the same entries (DX11HookDiscoveryProbeTest).
    HookLog("DX11: Scanning for pre-existing swapchains...");

    // First, try D3D10 route (the game is D3D10)
    if (hD3D10) {
        typedef HRESULT(WINAPI * PFN_D3D10CreateDeviceProbe)(IDXGIAdapter*, D3D10_DRIVER_TYPE, HMODULE, UINT, UINT,
                                                        ID3D10Device**);
        PFN_D3D10CreateDeviceProbe pD3D10CD = (PFN_D3D10CreateDeviceProbe)GetProcAddress(hD3D10, "D3D10CreateDevice");
        if (pD3D10CD) {
            // Same genuine-object rule as the D3D11 temp path below: foreign
            // hooks wrap device creation, and the temp probe must operate on
            // the real d3d10 object.
            uint8_t d3d10Entry[2] = {};
            if (TryReadCreateEntryBytes(reinterpret_cast<const void*>(pD3D10CD), d3d10Entry, "D3D10CreateDevice") &&
                ce::inline_hook_policy::IsPrependChainableEntryJump(d3d10Entry[0], d3d10Entry[1], true)) {
                void* bypass = InlineHook::CreateBypassTrampoline(reinterpret_cast<void*>(pD3D10CD));
                if (bypass) {
                    HookLogImportant(
                        "DX11: Bypassing entry patch on D3D10CreateDevice at %p (trampoline=%p) so the temp device "
                        "is the genuine d3d10 object",
                        reinterpret_cast<void*>(pD3D10CD), bypass);
                    pD3D10CD = reinterpret_cast<PFN_D3D10CreateDeviceProbe>(bypass);
                }
            }
            ID3D10Device* tempDevice = nullptr;
            // Use the REAL function, not our detour, to create a temp device
            HRESULT hr = pD3D10CD(NULL, D3D10_DRIVER_TYPE_WARP, NULL, 0, D3D10_SDK_VERSION, &tempDevice);
            if (FAILED(hr) || !tempDevice) {
                HookLogImportant(
                    "DX11: WARP temp D3D10 device for hook discovery failed (hr=0x%08lX); no hardware fallback, "
                    "D3D10 vtables come from the application's own objects",
                    static_cast<unsigned long>(hr));
            }
            if (SUCCEEDED(hr) && tempDevice) {
                // Get DXGI factory from temp device
                IDXGIDevice* dxgiDev = nullptr;
                if (SUCCEEDED(tempDevice->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev))) {
                    IDXGIAdapter* adapter = nullptr;
                    if (SUCCEEDED(dxgiDev->GetAdapter(&adapter))) {
                        IDXGIFactory* factory = nullptr;
                        if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), (void**)&factory))) {
                            // Create a temp hidden window for temp swapchain
                            HWND tempHwnd = CreateWindowExA(0, "STATIC", "TempDXGI", WS_OVERLAPPEDWINDOW, 0, 0, 100,
                                                            100, NULL, NULL, GetModuleHandle(NULL), NULL);
                            if (tempHwnd) {
                                DXGI_SWAP_CHAIN_DESC scd = {};
                                scd.BufferCount = 1;
                                scd.BufferDesc.Width = 100;
                                scd.BufferDesc.Height = 100;
                                scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                                scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                                scd.OutputWindow = tempHwnd;
                                scd.SampleDesc.Count = 1;
                                scd.Windowed = TRUE;
                                scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

                                IDXGISwapChain* tempSC = nullptr;
                                ScopedInternalDXGISwapchainProbe probeScope;
                                hr = factory->CreateSwapChain(tempDevice, &scd, &tempSC);
                                if (SUCCEEDED(hr) && tempSC) {
                                    HookLog(
                                        "DX11: Temp D3D10 swapchain created to install "
                                        "vtable hooks");
                                    tempSC->Release();
                                }
                                DestroyWindow(tempHwnd);
                            }
                            factory->Release();
                        }
                        adapter->Release();
                    }
                    dxgiDev->Release();
                }
                tempDevice->Release();
            }
        }
    }

    // If D3D10 isn't loaded (common for pure DX11 apps), still force install the
    // Present hook by creating a dummy D3D11 device+swapchain via the original
    // D3D11CreateDeviceAndSwapChain.
    if (hD3D11 && oD3D11CreateDeviceAndSwapChain) {
        HWND tempHwnd = CreateWindowExA(0, "STATIC", "TempD3D11", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, NULL, NULL,
                                        GetModuleHandle(NULL), NULL);
        if (tempHwnd) {
            DXGI_SWAP_CHAIN_DESC scd = {};
            scd.BufferCount = 1;
            scd.BufferDesc.Width = 100;
            scd.BufferDesc.Height = 100;
            scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.OutputWindow = tempHwnd;
            scd.SampleDesc.Count = 1;
            scd.Windowed = TRUE;
            scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

            D3D_FEATURE_LEVEL flOut = D3D_FEATURE_LEVEL_11_0;
            D3D_FEATURE_LEVEL flReq[] = {D3D_FEATURE_LEVEL_11_0};
            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* ctx = nullptr;
            IDXGISwapChain* sc = nullptr;

            PFN_D3D11CreateDeviceAndSwapChain pTempCreate =
                dx11_hook_s_oRealD3D11CreateDeviceAndSwapChain ? dx11_hook_s_oRealD3D11CreateDeviceAndSwapChain
                                                               : oD3D11CreateDeviceAndSwapChain;
            // The temp device/context/swapchain must be the GENUINE d3d11
            // objects. Foreign loader hooks (ReShade, OptiScaler, Special K,
            // Steam) wrap D3D11CreateDeviceAndSwapChain and return proxy
            // objects; DetectSwapChainAPITypeForDX11Hook then calls
            // GetDevice/Release through a mixed wrapper chain, and one wrapper
            // forwarded a garbage `this` into d3d11!Release (session
            // 20260813_024327). The entry may hold CE's own detour or a
            // foreign prepend; either way a bypass trampoline resumes in the
            // real function body, exactly like the temp-DXGI-factory path.
            uint8_t tempCreateEntry[2] = {};
            if (TryReadCreateEntryBytes(reinterpret_cast<const void*>(pTempCreate), tempCreateEntry,
                                        "D3D11CreateDeviceAndSwapChain") &&
                ce::inline_hook_policy::IsPrependChainableEntryJump(tempCreateEntry[0], tempCreateEntry[1], true)) {
                void* bypass = InlineHook::CreateBypassTrampoline(reinterpret_cast<void*>(pTempCreate));
                if (bypass) {
                    HookLogImportant(
                        "DX11: Bypassing entry patch on D3D11CreateDeviceAndSwapChain at %p (trampoline=%p) so the "
                        "temp device/swapchain are the genuine d3d11 objects",
                        reinterpret_cast<void*>(pTempCreate), bypass);
                    pTempCreate = reinterpret_cast<PFN_D3D11CreateDeviceAndSwapChain>(bypass);
                } else {
                    HookLogImportant(
                        "DX11: Could not bypass entry patch on D3D11CreateDeviceAndSwapChain at %p - the temp "
                        "device/swapchain may be third-party proxies",
                        reinterpret_cast<void*>(pTempCreate));
                }
            }

            // Translators also submit initialization work when these temporary objects are released.
            // Keep the probe scope alive through hook discovery and all object/window cleanup.
            ScopedInternalDXGISwapchainProbe probeScope;
            HRESULT hr = pTempCreate(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     flReq, 1, D3D11_SDK_VERSION, &scd, &sc, &dev, &flOut, &ctx);
            if (FAILED(hr) || !sc) {
                HookLogImportant(
                    "DX11: WARP temp D3D11 device/swapchain for hook discovery failed (hr=0x%08lX); no hardware "
                    "fallback, D3D11 vtables come from the application's own objects",
                    static_cast<unsigned long>(hr));
            } else {
                HookLog("DX11: Temp D3D11 hook-discovery device created with WARP request (fl=0x%X)",
                        static_cast<unsigned>(flOut));
            }
            if (SUCCEEDED(hr) && sc) {
                InstallVTableHooks(dev, ctx, sc);
                CWrapDXGISwapChain* wrappedSc = nullptr;
                IDXGISwapChain* realSc = nullptr;
                if (SUCCEEDED(sc->QueryInterface(IID_CWrapDXGISwapChain, (void**)&wrappedSc)) && wrappedSc) {
                    realSc = wrappedSc->GetReal();
                    wrappedSc->Release();
                }
                HookLog("DX11: Temp D3D11 install target (wrapper=%p, real=%p)", sc, realSc);
                DXGIShared::InstallHooks(realSc ? realSc : sc, true);
                HookLog("DX11: Temp D3D11 swapchain created to install vtable hooks");
            }

            if (sc)
                sc->Release();
            if (ctx)
                ctx->Release();
            if (dev)
                dev->Release();
            DestroyWindow(tempHwnd);
        }
    }
}

void DX11Hook::Shutdown() {
    HookLog("DX11Hook::Shutdown()");

    // Log diagnostic summary for sampler/prerender overrides
    {
        int afApplied = g_DiagSamplerAFApplied.load(std::memory_order_relaxed);
        int afReplaced = dx11_hook_g_DiagSamplerReplacementCreated.load(std::memory_order_relaxed);
        int afAllowed = dx11_hook_g_DiagSamplerAllowsAF.load(std::memory_order_relaxed);
        int afNoMips = dx11_hook_g_DiagSamplerSkipNoMips.load(std::memory_order_relaxed);
        int afBorder = dx11_hook_g_DiagSamplerSkipBorder.load(std::memory_order_relaxed);
        int afReduction = dx11_hook_g_DiagSamplerSkipReduction.load(std::memory_order_relaxed);
        int afComparison = dx11_hook_g_DiagSamplerSkipComparison.load(std::memory_order_relaxed);
        int afStage = dx11_hook_g_DiagSamplerSkipStage.load(std::memory_order_relaxed);
        int afNoShader = dx11_hook_g_DiagSamplerSkipNoShader.load(std::memory_order_relaxed);
        int afNoShaderMeta = dx11_hook_g_DiagSamplerSkipNoShaderMetadata.load(std::memory_order_relaxed);
        int afShaderUnused = dx11_hook_g_DiagSamplerSkipShaderUnused.load(std::memory_order_relaxed);
        int afExplicitSample = dx11_hook_g_DiagSamplerSkipExplicitSample.load(std::memory_order_relaxed);
        int afAllowLod = dx11_hook_g_DiagSamplerAllowLodSample.load(std::memory_order_relaxed);
        int afNoSRV = dx11_hook_g_DiagSamplerSkipNoSRV.load(std::memory_order_relaxed);
        int afFormat = dx11_hook_g_DiagSamplerSkipFormat.load(std::memory_order_relaxed);
        int afSingleMip = dx11_hook_g_DiagSamplerSkipSingleMip.load(std::memory_order_relaxed);
        int afNonColor = dx11_hook_g_DiagSamplerSkipNonColorResource.load(std::memory_order_relaxed);
        int afUnsafe = dx11_hook_g_DiagSamplerSkipUnsafeResource.load(std::memory_order_relaxed);
        int afRuntimeHooks = dx11_hook_g_DiagSamplerRuntimeHookInstalled.load(std::memory_order_relaxed);
        int afDrawReconcile = dx11_hook_g_DiagSamplerDrawReconcileCalls.load(std::memory_order_relaxed);
        const unsigned long long afReconcileSlots = DX11Hook_ReconciledSamplerSlots();
        int afBindDeferred = dx11_hook_g_DiagSamplerBindDeferred.load(std::memory_order_relaxed);
        int afEffectiveBindCalls = dx11_hook_g_DiagSamplerEffectiveBindCalls.load(std::memory_order_relaxed);
        int afEffectiveBinds = dx11_hook_g_DiagSamplerEffectiveBinds.load(std::memory_order_relaxed);
        int afEffectiveBindSkips = dx11_hook_g_DiagSamplerEffectiveBindSkips.load(std::memory_order_relaxed);
        int afBootstrapComplete = dx11_hook_g_DiagDeferredAFBootstrapComplete.load(std::memory_order_relaxed);
        int afBootstrapRetry = dx11_hook_g_DiagDeferredAFBootstrapRetry.load(std::memory_order_relaxed);
        int afBootstrapDisabled = dx11_hook_g_DiagDeferredAFBootstrapDisabled.load(std::memory_order_relaxed);
        int afContextVTables = dx11_hook_g_DiagD3D11ContextVTablesHooked.load(std::memory_order_relaxed);
        int afContextHookSkips = dx11_hook_g_DiagD3D11ContextHookSkips.load(std::memory_order_relaxed);
        int afDeferredContexts = dx11_hook_g_DiagCreateDeferredContext11.load(std::memory_order_relaxed);
        int afExecuteCommandLists = dx11_hook_g_DiagExecuteCommandList11.load(std::memory_order_relaxed);
        int mipBias = g_DiagSamplerMipBiasApplied.load(std::memory_order_relaxed);
        int mipOverride = g_DiagSamplerMipOverride.load(std::memory_order_relaxed);
        int prerenderFrames = dx11_hook_g_DiagPrerenderFrames.load(std::memory_order_relaxed);
        int prerenderWaits = dx11_hook_g_DiagPrerenderWaits.load(std::memory_order_relaxed);
        HookLog(
            "DX11: Override summary: AF_allowed=%d AF_applied=%d AF_replaced=%d AF_runtimeHooks=%d "
            "AF_skip(noMips=%d border=%d reduction=%d comp=%d stage=%d "
            "noShader=%d noShaderMeta=%d shaderUnused=%d explicitSample=%d noSRV=%d fmt=%d singleMip=%d "
            "nonColor=%d unsafe=%d) AF_lodAllowed=%d bindDeferred=%d effectiveBindCalls=%d effectiveBinds=%d "
            "bindSkips=%d drawReconcile=%d reconcileSlots=%llu "
            "bootstrap(complete=%d retry=%d disabled=%d) "
            "contextVTables=%d contextHookSkips=%d deferredContexts=%d executeCommandLists=%d "
            "mipBias=%d mipOverride=%d prerender(frames=%d waits=%d)",
            afAllowed, afApplied, afReplaced, afRuntimeHooks, afNoMips, afBorder, afReduction, afComparison, afStage,
            afNoShader, afNoShaderMeta, afShaderUnused, afExplicitSample, afNoSRV, afFormat, afSingleMip, afNonColor,
            afUnsafe, afAllowLod, afBindDeferred, afEffectiveBindCalls, afEffectiveBinds, afEffectiveBindSkips,
            afDrawReconcile, afReconcileSlots, afBootstrapComplete, afBootstrapRetry, afBootstrapDisabled,
            afContextVTables, afContextHookSkips, afDeferredContexts, afExecuteCommandLists, mipBias, mipOverride,
            prerenderFrames, prerenderWaits);
    }

    // Cleanup OverlayAdapter
    if (g_OverlayAdapter.IsInitialized()) {
        g_OverlayAdapter.Shutdown();
    }

    // Replacements die with the game's samplers; dropping the states releases CE's memoized ones.
    AdvanceSamplerPolicyEpoch11();
    ReleaseAllTrackedContextStates11();
    ClearDeferredAFBootstraps11();
    ReleaseD3D11PrerenderState();

    dx11_hook_g_DX11Capture.Cleanup();
    dx11_hook_g_overlayViews.Clear([](ID3D11RenderTargetView* view) { g_DeferredRelease.Queue(view); });
    dx11_hook_g_overlayViews10.Clear([](ID3D10RenderTargetView* view) { g_DeferredRelease.Queue(view); });
    dx11_hook_g_mainRenderTargetView = nullptr;
    dx11_hook_g_mainRenderTargetView10 = nullptr;

    // Flush deferred release queue
    g_DeferredRelease.Process();
}

void DX11Hook::OnHostDisconnect() {
    // Log diagnostic summary for sampler/prerender overrides
    {
        int afApplied = g_DiagSamplerAFApplied.load(std::memory_order_relaxed);
        int afReplaced = dx11_hook_g_DiagSamplerReplacementCreated.load(std::memory_order_relaxed);
        int afAllowed = dx11_hook_g_DiagSamplerAllowsAF.load(std::memory_order_relaxed);
        int afNoMips = dx11_hook_g_DiagSamplerSkipNoMips.load(std::memory_order_relaxed);
        int afBorder = dx11_hook_g_DiagSamplerSkipBorder.load(std::memory_order_relaxed);
        int afReduction = dx11_hook_g_DiagSamplerSkipReduction.load(std::memory_order_relaxed);
        int afComparison = dx11_hook_g_DiagSamplerSkipComparison.load(std::memory_order_relaxed);
        int afStage = dx11_hook_g_DiagSamplerSkipStage.load(std::memory_order_relaxed);
        int afNoShader = dx11_hook_g_DiagSamplerSkipNoShader.load(std::memory_order_relaxed);
        int afNoShaderMeta = dx11_hook_g_DiagSamplerSkipNoShaderMetadata.load(std::memory_order_relaxed);
        int afShaderUnused = dx11_hook_g_DiagSamplerSkipShaderUnused.load(std::memory_order_relaxed);
        int afExplicitSample = dx11_hook_g_DiagSamplerSkipExplicitSample.load(std::memory_order_relaxed);
        int afAllowLod = dx11_hook_g_DiagSamplerAllowLodSample.load(std::memory_order_relaxed);
        int afNoSRV = dx11_hook_g_DiagSamplerSkipNoSRV.load(std::memory_order_relaxed);
        int afFormat = dx11_hook_g_DiagSamplerSkipFormat.load(std::memory_order_relaxed);
        int afSingleMip = dx11_hook_g_DiagSamplerSkipSingleMip.load(std::memory_order_relaxed);
        int afNonColor = dx11_hook_g_DiagSamplerSkipNonColorResource.load(std::memory_order_relaxed);
        int afUnsafe = dx11_hook_g_DiagSamplerSkipUnsafeResource.load(std::memory_order_relaxed);
        int afRuntimeHooks = dx11_hook_g_DiagSamplerRuntimeHookInstalled.load(std::memory_order_relaxed);
        int afDrawReconcile = dx11_hook_g_DiagSamplerDrawReconcileCalls.load(std::memory_order_relaxed);
        const unsigned long long afReconcileSlots = DX11Hook_ReconciledSamplerSlots();
        int afBindDeferred = dx11_hook_g_DiagSamplerBindDeferred.load(std::memory_order_relaxed);
        int afEffectiveBindCalls = dx11_hook_g_DiagSamplerEffectiveBindCalls.load(std::memory_order_relaxed);
        int afEffectiveBinds = dx11_hook_g_DiagSamplerEffectiveBinds.load(std::memory_order_relaxed);
        int afEffectiveBindSkips = dx11_hook_g_DiagSamplerEffectiveBindSkips.load(std::memory_order_relaxed);
        int afBootstrapComplete = dx11_hook_g_DiagDeferredAFBootstrapComplete.load(std::memory_order_relaxed);
        int afBootstrapRetry = dx11_hook_g_DiagDeferredAFBootstrapRetry.load(std::memory_order_relaxed);
        int afBootstrapDisabled = dx11_hook_g_DiagDeferredAFBootstrapDisabled.load(std::memory_order_relaxed);
        int afContextVTables = dx11_hook_g_DiagD3D11ContextVTablesHooked.load(std::memory_order_relaxed);
        int afContextHookSkips = dx11_hook_g_DiagD3D11ContextHookSkips.load(std::memory_order_relaxed);
        int afDeferredContexts = dx11_hook_g_DiagCreateDeferredContext11.load(std::memory_order_relaxed);
        int afExecuteCommandLists = dx11_hook_g_DiagExecuteCommandList11.load(std::memory_order_relaxed);
        int mipBias = g_DiagSamplerMipBiasApplied.load(std::memory_order_relaxed);
        int mipOverride = g_DiagSamplerMipOverride.load(std::memory_order_relaxed);
        int prerenderFrames = dx11_hook_g_DiagPrerenderFrames.load(std::memory_order_relaxed);
        int prerenderWaits = dx11_hook_g_DiagPrerenderWaits.load(std::memory_order_relaxed);
        HookLog(
            "DX11: Override summary: AF_allowed=%d AF_applied=%d AF_replaced=%d AF_runtimeHooks=%d "
            "AF_skip(noMips=%d border=%d reduction=%d comp=%d stage=%d "
            "noShader=%d noShaderMeta=%d shaderUnused=%d explicitSample=%d noSRV=%d fmt=%d singleMip=%d "
            "nonColor=%d unsafe=%d) AF_lodAllowed=%d bindDeferred=%d effectiveBindCalls=%d effectiveBinds=%d "
            "bindSkips=%d drawReconcile=%d reconcileSlots=%llu "
            "bootstrap(complete=%d retry=%d disabled=%d) "
            "contextVTables=%d contextHookSkips=%d deferredContexts=%d executeCommandLists=%d "
            "mipBias=%d mipOverride=%d prerender(frames=%d waits=%d)",
            afAllowed, afApplied, afReplaced, afRuntimeHooks, afNoMips, afBorder, afReduction, afComparison, afStage,
            afNoShader, afNoShaderMeta, afShaderUnused, afExplicitSample, afNoSRV, afFormat, afSingleMip, afNonColor,
            afUnsafe, afAllowLod, afBindDeferred, afEffectiveBindCalls, afEffectiveBinds, afEffectiveBindSkips,
            afDrawReconcile, afReconcileSlots, afBootstrapComplete, afBootstrapRetry, afBootstrapDisabled,
            afContextVTables, afContextHookSkips, afDeferredContexts, afExecuteCommandLists, mipBias, mipOverride,
            prerenderFrames, prerenderWaits);
    }
    HookLog("DX11Hook::OnHostDisconnect() - ready for reconnection");
    // DX11 capture is synchronous, nothing to stop
    // Just cleanup for potential new session
    AdvanceSamplerPolicyEpoch11();
    ReleaseTrackedShaderResources11();
    ClearDeferredAFBootstraps11();
    dx11_hook_g_DX11Capture.Cleanup();
}
