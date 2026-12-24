#include "windows_gpu_scheduling.h"
#include "common/platform/hags_query.h"

#include <dxgi.h>
#include <algorithm>
#include <cstdio>

namespace ce::windows_gpu_scheduling {
namespace {

struct RtlOsVersionInfo {
    ULONG size;
    ULONG majorVersion;
    ULONG minorVersion;
    ULONG buildNumber;
    ULONG platformId;
    WCHAR csdVersion[128];
};

uint32_t QueryWindowsBuild() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfo*);
    auto rtlGetVersion = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    if (!rtlGetVersion) {
        return 0;
    }
    RtlOsVersionInfo version{};
    version.size = sizeof(version);
    return rtlGetVersion(&version) >= 0 ? version.buildNumber : 0;
}

bool ResolveAdapter(const LUID& luid, IDXGIAdapter** outAdapter) {
    if (!outAdapter) {
        return false;
    }
    *outAdapter = nullptr;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    for (UINT index = 0;; ++index) {
        IDXGIAdapter* adapter = nullptr;
        const HRESULT hr = factory->EnumAdapters(index, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr) || !adapter) {
            continue;
        }
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc)) && SameLuid(desc.AdapterLuid, luid)) {
            *outAdapter = adapter;
            factory->Release();
            return true;
        }
        adapter->Release();
    }
    factory->Release();
    return false;
}

}  // namespace

bool SameLuid(const LUID& lhs, const LUID& rhs) {
    return lhs.LowPart == rhs.LowPart && lhs.HighPart == rhs.HighPart;
}

std::string FormatLuid(const LUID& luid) {
    char text[32]{};
    std::snprintf(text, sizeof(text), "%08lX:%08lX", static_cast<unsigned long>(luid.HighPart),
                  static_cast<unsigned long>(luid.LowPart));
    return text;
}

bool GetAdapterLuid(ID3D11Device* device, LUID& luid) {
    luid = {};
    if (!device) {
        return false;
    }
    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || !dxgiDevice) {
        return false;
    }
    IDXGIAdapter* adapter = nullptr;
    const HRESULT hr = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(hr) || !adapter) {
        return false;
    }
    DXGI_ADAPTER_DESC desc{};
    const bool ok = SUCCEEDED(adapter->GetDesc(&desc));
    adapter->Release();
    if (ok) {
        luid = desc.AdapterLuid;
    }
    return ok;
}

bool QueryAdapterSchedulingEnvironment(ID3D11Device* device, AdapterSchedulingEnvironment& environment) {
    LUID luid{};
    return GetAdapterLuid(device, luid) && QueryAdapterSchedulingEnvironment(luid, environment);
}

bool QueryAdapterSchedulingEnvironment(const LUID& luid, AdapterSchedulingEnvironment& environment) {
    environment = {};
    environment.luid = luid;
    environment.windowsBuild = QueryWindowsBuild();

    IDXGIAdapter* adapter = nullptr;
    if (ResolveAdapter(luid, &adapter) && adapter) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc))) {
            environment.description = desc.Description;
            environment.vendorId = desc.VendorId;
            environment.deviceId = desc.DeviceId;
        }
        LARGE_INTEGER driverVersion{};
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driverVersion))) {
            environment.driverVersion = static_cast<uint64_t>(driverVersion.QuadPart);
        }
        adapter->Release();
    }

    const ce::gpu_scheduling::HagsQuery query = ce::gpu_scheduling::QueryHags(luid);
    environment.hags = query.status;
    environment.openStatus = query.openStatus;
    environment.caps27Status = query.caps27Status;
    environment.caps29Status = query.caps29Status;
    environment.closeStatus = query.closeStatus;
    return environment.hags.querySucceeded;
}

}  // namespace ce::windows_gpu_scheduling
