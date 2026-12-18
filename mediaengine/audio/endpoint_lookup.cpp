#include "endpoint_lookup.h"

#include <propsys.h>
#include <windows.h>

#include <vector>

#include "common/config/audio_device_selector.h"
#include "common/platform/raii_helpers.h"
#include "mediaengine/engine/mediaengine.h"  // DLL_Log

namespace ce::audio {
namespace {

// PKEY_Device_FriendlyName, defined here because the header's definition needs INITGUID in exactly one unit.
constexpr PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
                                       14};

std::wstring Wide(const std::string& text) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 1)
        return {};
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    wide.pop_back();  // the terminator
    return wide;
}

std::string Utf8(const wchar_t* wide) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
        return {};
    std::string text(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), length, nullptr, nullptr);
    text.pop_back();  // the terminator
    return text;
}

bool IsActive(IMMDevice* device) {
    DWORD state = 0;
    return SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE;
}

bool HasFlow(IMMDevice* device, EDataFlow flow) {
    ce::ComGuard<IMMEndpoint> endpoint;
    EDataFlow actual = eAll;
    return SUCCEEDED(device->QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(endpoint.put()))) &&
           endpoint && SUCCEEDED(endpoint->GetDataFlow(&actual)) && actual == flow;
}

}  // namespace

std::string EndpointFriendlyName(IMMDevice* device) {
    ce::ComGuard<IPropertyStore> properties;
    if (!device || FAILED(device->OpenPropertyStore(STGM_READ, properties.put())) || !properties)
        return {};
    PROPVARIANT value = {};
    std::string name;
    if (SUCCEEDED(properties->GetValue(kFriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal)
        name = Utf8(value.pwszVal);
    PropVariantClear(&value);
    return name;
}

std::string EndpointId(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (!device || FAILED(device->GetId(&id)) || !id)
        return {};
    std::string text = Utf8(id);
    CoTaskMemFree(id);
    return text;
}

std::optional<ERole> FollowedRole(const std::string& selector) {
    switch (ce::audio_device::ClassifySelector(selector)) {
        case ce::audio_device::Selector::Default:
            return eConsole;
        case ce::audio_device::Selector::Communications:
            return eCommunications;
        case ce::audio_device::Selector::Device:
            break;
    }
    return std::nullopt;
}

IMMDevice* FindEndpoint(IMMDeviceEnumerator* enumerator, const std::string& selector, EDataFlow flow) {
    if (!enumerator)
        return nullptr;
    const char* const kind = flow == eRender ? "output" : "input";
    IMMDevice* device = nullptr;
    if (const auto role = FollowedRole(selector)) {
        const HRESULT result = enumerator->GetDefaultAudioEndpoint(flow, *role, &device);
        if (FAILED(result) || !device)
            DLL_Log("[AudioEndpoint] Windows has no default %s (role=%d, 0x%lx)", kind, static_cast<int>(*role),
                    static_cast<unsigned long>(result));
        return device;
    }

    // GetDevice also answers with unplugged and disabled endpoints, and with one of the other flow.
    const std::wstring wide = Wide(selector);
    if (!wide.empty() && SUCCEEDED(enumerator->GetDevice(wide.c_str(), &device)) && device) {
        if (IsActive(device) && HasFlow(device, flow))
            return device;
        DLL_Log("[AudioEndpoint] The %s with this id is not active: %s", kind, selector.c_str());
        device->Release();
        return nullptr;
    }

    ce::ComGuard<IMMDeviceCollection> present;
    UINT count = 0;
    if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, present.put())) || !present ||
        FAILED(present->GetCount(&count)))
        return nullptr;
    std::vector<std::string> names(count);
    for (UINT index = 0; index < count; ++index) {
        ce::ComGuard<IMMDevice> candidate;
        if (SUCCEEDED(present->Item(index, candidate.put())))
            names[index] = EndpointFriendlyName(candidate.get());
    }
    const auto match = ce::audio_device::MatchName(names, selector);
    if (!match)
        return nullptr;
    if (match->sameName > 1) {
        DLL_Log("[AudioEndpoint] WARNING: %zu %ss are called '%s'; using the first one. Its id in the settings would tell "
                "them apart",
                match->sameName, kind, selector.c_str());
    }
    if (match->renumbered)
        DLL_Log("[AudioEndpoint] '%s' is now called '%s'", selector.c_str(), names[match->index].c_str());
    return SUCCEEDED(present->Item(static_cast<UINT>(match->index), &device)) ? device : nullptr;
}

}  // namespace ce::audio
