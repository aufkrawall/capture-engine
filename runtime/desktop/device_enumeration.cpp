// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The OS side of the API 2.3 device lists: Core Audio for the audio endpoints, Media Foundation for the cameras and for
// which encoder transforms Windows has registered, DXGI for the adapter vendors. These queries and their records are
// declared in common/platform/device_sources.h, the only header both runtime/api and this unit may include
// (tools/module_boundaries.json); the item fill, the encoder table and the ce_*_info_t types live in
// runtime/api/device_lists.cpp.
#include "common/platform/device_sources.h"

#include <windows.h>

#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mmdeviceapi.h>
#include <propsys.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "common/logging/logging.h"
#include "common/platform/raii_helpers.h"
#include "common/platform/secure_dll_loading.h"

namespace {

// PKEY_Device_FriendlyName as a local constant: functiondiscoverykeys_devpkey.h only defines its property keys when
// INITGUID is set, which is the same reason the audio capture path carries the key itself
// (mediaengine/audio/audio_capture.cpp) and what keeps this unit free of a propsys import.
constexpr PROPERTYKEY kDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

// The four Media Foundation device-source keys this unit asks for, carried locally for the same reason: mfidl.h
// declares them as extern GUIDs (guiddef.h defines them only under INITGUID) and mfuuid.dll's import library is not
// on cengine.dll's link line, so taking them from the header would leave the runtime with undefined references. The
// values are the ones mfidl.h declares.
constexpr GUID kSourceTypeAttribute = {0xc60ac5fe, 0x252a, 0x478f, {0xa0, 0xef, 0xbc, 0x8f, 0xa5, 0xf7, 0xca, 0xd3}};
constexpr GUID kVideoCaptureSourceType = {0x8ac3587a, 0x4ae7, 0x42d8, {0x99, 0xe0, 0x0a, 0x60, 0x13, 0xee, 0xf9, 0x0f}};
constexpr GUID kFriendlyNameAttribute = {0x60d0e559, 0x52f8, 0x4fa2, {0xbb, 0xce, 0xac, 0xdb, 0x34, 0xa8, 0xec, 0x01}};
constexpr GUID kSymbolicLinkAttribute = {0x58f0aad8, 0x22bf, 0x4f8a, {0xbb, 0x3d, 0xd2, 0xc4, 0x97, 0x8c, 0x6e, 0x2f}};

// The encoder probe's identities, carried locally the same way: the videos media type, the three output subtypes a
// codec maps to and the transform category MFTEnumEx is asked for (MFT_CATEGORY_VIDEO_ENCODER).
constexpr GUID kMediaTypeVideo = {0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kVideoFormatH264 = {0x34363248, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kVideoFormatHevc = {0x43564548, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kVideoFormatAv1 = {0x31305641, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID kVideoEncoderCategory = {0xf79eac7d, 0xe545, 0x4387, {0xbd, 0xee, 0xd6, 0x47, 0xd7, 0xbd, 0xe4, 0x2a}};

// MFStartup and friends live in mfplat.dll, MFEnumDeviceSources in mf.dll. cengine.dll's link line names neither
// import library (tools/build/build_project.py's ce_link_flags) and the face-camera path resolves them at run time for
// that reason, so this does the same instead of widening the runtime's imports.
using MfStartupFn = HRESULT(WINAPI*)(ULONG, ULONG);
using MfShutdownFn = HRESULT(WINAPI*)();
using MfCreateAttributesFn = HRESULT(WINAPI*)(IMFAttributes**, UINT32);
using MfEnumDeviceSourcesFn = HRESULT(WINAPI*)(IMFAttributes*, IMFActivate***, UINT32*);

// The SDK's own MFT_REGISTER_TYPE_INFO, not a copy: the enumeration's prototype comes from mfapi.h now, and a
// structurally identical local struct is still a different type to the compiler. Declaring the parameter with the
// SDK name keeps the call type-correct without linking anything - the struct is two GUIDs, no import.
using RegisterTypeInfo = MFT_REGISTER_TYPE_INFO;
// The prototype comes from the header rather than from a copy: the copy carried an IMFAttributes* parameter, which
// belongs to the legacy MFTEnum. Seven parameters against the export's six put the out-array in the wrong slot, so
// every Media Foundation row answered unavailable on every machine - or mfplat wrote through a null pointer.
using MftEnumExFn = decltype(&MFTEnumEx);

// MFT_ENUM_HARDWARE_VENDOR_ID_Attribute: "VEN_10DE" on a transform a graphics driver registered.
constexpr GUID kHardwareVendorAttribute = {0x3aecb0cc, 0x035b, 0x4bcc, {0x81, 0x85, 0x2b, 0x8d, 0x55, 0x1e, 0xf3, 0xaf}};

// MFT_ENUM_FLAG_ALL | MFT_ENUM_FLAG_SORTANDFILTER: every registered encoder transform, hardware MFTs included, sorted
// and filtered the way MFTEnumEx documents.
constexpr UINT32 kEnumAllTransformsSorted = 0x3F | 0x40;

// UTF-8 of one wide string, empty when unreadable.
std::string Narrow(const wchar_t* value) {
    if (!value)
        return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1)
        return {};
    std::string result(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, value, -1, result.data(), bytes, nullptr, nullptr) == 0)
        return {};
    result.pop_back();  // the terminator the conversion counted
    return result;
}

// One per-call apartment. The enumerations may be called from any thread and must never assume the caller
// initialised COM, so each call takes its own reference. A thread that already has an apartment in another mode
// answers RPC_E_CHANGED_MODE: the apartment stays, our reference was never taken, and no CoUninitialize balances it
// (the rule the engine thread and the face-camera worker follow, llm-wiki/library/08).
class ComApartment {
public:
    ComApartment() : owned_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComApartment() {
        if (owned_)
            CoUninitialize();
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

private:
    bool owned_ = false;
};

// One entry point of one of those modules, or null when the module is absent or does not export it.
template <class Fn>
Fn Symbol(const ce::ModuleGuard& module, const char* name) {
    return module ? reinterpret_cast<Fn>(GetProcAddress(module.get(), name)) : nullptr;
}

// One Media Foundation session for one call, on the same principle as the apartment above: the platform reference
// MFStartup takes is released by MFShutdown in the destructor, so a std::bad_alloc from a name string or a push_back
// while the list is being built cannot leak it for the process lifetime. MFStartup and MFShutdown are reference
// counted, and this releases exactly the one reference it took.
class MfPlatform {
public:
    MfPlatform()
        : module_(ce::security::LoadSystemLibrary(L"mfplat.dll")),
          startup_(Symbol<MfStartupFn>(module_, "MFStartup")),
          shutdown_(Symbol<MfShutdownFn>(module_, "MFShutdown")),
          createAttributes_(Symbol<MfCreateAttributesFn>(module_, "MFCreateAttributes")),
          enumTransforms_(Symbol<MftEnumExFn>(module_, "MFTEnumEx")) {
        if (startup_) {
            startupResult_ = startup_(MF_VERSION, MFSTARTUP_FULL);
            started_ = SUCCEEDED(startupResult_);
        }
    }
    ~MfPlatform() {
        if (started_ && shutdown_)
            shutdown_();
    }
    MfPlatform(const MfPlatform&) = delete;
    MfPlatform& operator=(const MfPlatform&) = delete;

    bool started() const { return started_; }
    HRESULT startupResult() const { return startupResult_; }
    MfCreateAttributesFn createAttributes() const { return createAttributes_; }
    MftEnumExFn enumTransforms() const { return enumTransforms_; }

private:
    ce::ModuleGuard module_;
    MfStartupFn startup_ = nullptr;
    MfShutdownFn shutdown_ = nullptr;
    MfCreateAttributesFn createAttributes_ = nullptr;
    MftEnumExFn enumTransforms_ = nullptr;
    HRESULT startupResult_ = E_FAIL;
    bool started_ = false;
};

// IMMDevice::GetId as UTF-16, so the default comparison needs no second conversion.
std::wstring EndpointId(IMMDevice* device) {
    if (!device)
        return {};
    LPWSTR id = nullptr;
    if (FAILED(device->GetId(&id)) || !id)
        return {};
    std::wstring result(id);
    CoTaskMemFree(id);
    return result;
}

// PKEY_Device_FriendlyName of an endpoint ("Microphone (USB Audio)"), empty when it cannot be read.
std::string EndpointFriendlyName(IMMDevice* device) {
    ce::ComGuard<IPropertyStore> properties;
    if (!device || FAILED(device->OpenPropertyStore(STGM_READ, properties.put())) || !properties)
        return {};
    PROPVARIANT value{};
    if (FAILED(properties->GetValue(kDeviceFriendlyName, &value)))
        return {};
    std::string name;
    if (value.vt == VT_LPWSTR && value.pwszVal)
        name = Narrow(value.pwszVal);
    if (value.vt == VT_LPWSTR && value.pwszVal)
        CoTaskMemFree(value.pwszVal);
    return name;
}

// One attribute of an activation object as UTF-8, empty when it is absent.
std::string AttributeText(IMFActivate* activate, REFGUID key) {
    if (!activate)
        return {};
    LPWSTR value = nullptr;
    UINT32 length = 0;
    if (FAILED(activate->GetAllocatedString(key, &value, &length)) || !value)
        return {};
    const std::string text = Narrow(value);
    CoTaskMemFree(value);
    return text;
}

// The video-capture sources of this machine.
bool EnumerateVideoCaptureSources(const MfCreateAttributesFn& createAttributes,
                                  const MfEnumDeviceSourcesFn& enumerate, std::vector<ce::devices::Camera>& cameras) {
    ce::ComGuard<IMFAttributes> attributes;
    if (FAILED(createAttributes(attributes.put(), 1)) || !attributes ||
        FAILED(attributes->SetGUID(kSourceTypeAttribute, kVideoCaptureSourceType))) {
        return false;
    }
    IMFActivate** devices = nullptr;
    UINT32 deviceCount = 0;
    const HRESULT hr = enumerate(attributes.get(), &devices, &deviceCount);
    if (FAILED(hr) || !devices) {
        // An empty device list is a machine without a camera; the platform frees nothing in that case either.
        CoTaskMemFree(static_cast<void*>(devices));
        return SUCCEEDED(hr);
    }
    for (UINT32 index = 0; index < deviceCount; ++index) {
        IMFActivate* candidate = devices[index];
        ce::devices::Camera camera;
        camera.id = AttributeText(candidate, kSymbolicLinkAttribute);
        camera.name = AttributeText(candidate, kFriendlyNameAttribute);
        // Nothing in the tree defines a default camera: `device=default` takes the first source the enumeration
        // returns (mediaengine/video/face_camera_capture.cpp), which is not a stable device to point a page at.
        camera.isDefault = false;
        if (!camera.id.empty())  // a source without a symbolic link cannot be a camera= value
            cameras.push_back(std::move(camera));
        candidate->Release();
    }
    CoTaskMemFree(static_cast<void*>(devices));
    return true;
}

// Whether an encoder transform for `outputSubtype` is registered: the transform the mf wrapper would activate for that
// codec. False when the enumeration itself failed, which the caller reports as unavailable - a transform this unit
// could not look up is not one a recording may rely on. The drivers' own transforms among them go to `hardware`.
bool EncoderTransformRegistered(const MfPlatform& platform, const GUID& outputSubtype, ce::devices::EncoderCodec codec,
                                std::vector<ce::devices::MediaFoundationEncoders::Hardware>& hardware) {
    const RegisterTypeInfo output{kMediaTypeVideo, outputSubtype};
    IMFActivate** transforms = nullptr;
    UINT32 count = 0;
    const HRESULT hr = platform.enumTransforms()(kVideoEncoderCategory, kEnumAllTransformsSorted, nullptr, &output,
                                                 &transforms, &count);
    if (transforms) {
        for (UINT32 index = 0; index < count; ++index) {
            if (!transforms[index])
                continue;
            const std::string vendor = AttributeText(transforms[index], kHardwareVendorAttribute);
            if (vendor.rfind("VEN_", 0) == 0)
                hardware.push_back({static_cast<uint32_t>(std::strtoul(vendor.c_str() + 4, nullptr, 16)), codec});
            transforms[index]->Release();
        }
        CoTaskMemFree(static_cast<void*>(transforms));
    }
    return SUCCEEDED(hr) && count > 0;
}

}  // namespace

namespace ce::devices {

bool ListAudioEndpoints(std::vector<AudioEndpoint>& endpoints) {
    ComApartment apartment;
    ce::ComGuard<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(enumerator.put()))) ||
        !enumerator) {
        LogWarn("[Devices] the Core Audio device enumerator is unavailable");
        return false;
    }
    for (const EDataFlow flow : {eRender, eCapture}) {
        const bool render = flow == eRender;
        // The role the capture path resolves its default with (IMMDeviceEnumerator::GetDefaultAudioEndpoint(eConsole)
        // in mediaengine/audio/audio_capture.cpp), so the "default" a page marks is the one a recording without a
        // device= would use.
        std::wstring defaultId;
        {
            ce::ComGuard<IMMDevice> defaultDevice;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eConsole, defaultDevice.put())) && defaultDevice)
                defaultId = EndpointId(defaultDevice.get());
        }
        ce::ComGuard<IMMDeviceCollection> collection;
        if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, collection.put())) || !collection) {
            LogWarn("[Devices] the active %s endpoints cannot be listed", render ? "render" : "capture");
            return false;
        }
        UINT count = 0;
        if (FAILED(collection->GetCount(&count))) {
            LogWarn("[Devices] the active %s endpoint count cannot be read", render ? "render" : "capture");
            return false;
        }
        for (UINT index = 0; index < count; ++index) {
            ce::ComGuard<IMMDevice> device;
            if (FAILED(collection->Item(index, device.put())) || !device)
                continue;
            const std::wstring id = EndpointId(device.get());
            if (id.empty())
                continue;  // an endpoint without an id cannot be a device= value
            AudioEndpoint endpoint;
            endpoint.id = Narrow(id.c_str());
            endpoint.name = EndpointFriendlyName(device.get());
            endpoint.capture = !render;
            endpoint.isDefault = !defaultId.empty() && id == defaultId;
            endpoints.push_back(std::move(endpoint));
        }
    }
    return true;
}

bool ListCameras(std::vector<Camera>& cameras) {
    ComApartment apartment;
    MfPlatform platform;
    ce::ModuleGuard deviceModule(ce::security::LoadSystemLibrary(L"mf.dll"));
    const MfEnumDeviceSourcesFn enumerate = Symbol<MfEnumDeviceSourcesFn>(deviceModule, "MFEnumDeviceSources");
    const MfCreateAttributesFn createAttributes = platform.createAttributes();
    if (!platform.started() || !createAttributes || !enumerate) {
        LogWarn("[Devices] Media Foundation device enumeration is unavailable (mfplat.dll or mf.dll is missing an "
                "entry point, or the platform did not start: HR=%lx)",
                static_cast<unsigned long>(platform.startupResult()));
        return false;
    }
    std::vector<Camera> found;
    if (!EnumerateVideoCaptureSources(createAttributes, enumerate, found)) {
        LogWarn("[Devices] the Media Foundation video-capture sources cannot be listed");
        return false;
    }
    cameras = std::move(found);
    return true;
}

bool ListMediaFoundationEncoders(MediaFoundationEncoders& encoders) {
    encoders = MediaFoundationEncoders{};
    ComApartment apartment;
    MfPlatform platform;
    if (!platform.started() || !platform.enumTransforms()) {
        LogWarn("[Devices] Media Foundation encoder enumeration is unavailable (mfplat.dll is missing MFTEnumEx, or "
                "the platform did not start: HR=%lx)",
                static_cast<unsigned long>(platform.startupResult()));
        return false;
    }
    encoders.h264 = EncoderTransformRegistered(platform, kVideoFormatH264, EncoderCodec::kH264, encoders.hardware);
    encoders.hevc = EncoderTransformRegistered(platform, kVideoFormatHevc, EncoderCodec::kHevc, encoders.hardware);
    encoders.av1 = EncoderTransformRegistered(platform, kVideoFormatAv1, EncoderCodec::kAv1, encoders.hardware);
    std::string drivers;
    for (const MediaFoundationEncoders::Hardware& entry : encoders.hardware) {
        char text[32];
        snprintf(text, sizeof(text), " %04X:%d", entry.vendor, static_cast<int>(entry.codec));
        if (drivers.size() < 128)
            drivers += text;
    }
    LogDebug("[Devices] Media Foundation encoder transforms: h264=%d hevc=%d av1=%d drivers(vendor:codec)=%s",
             encoders.h264 ? 1 : 0, encoders.hevc ? 1 : 0, encoders.av1 ? 1 : 0,
             drivers.empty() ? " none" : drivers.c_str());
    return true;
}

bool ListAdapterVendors(AdapterVendors& vendors) {
    ce::ComGuard<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) || !factory) {
        LogWarn("[Devices] the DXGI factory is unavailable, so no encoder hardware can be read");
        return false;
    }
    for (UINT index = 0;; ++index) {
        ce::ComGuard<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(index, adapter.put()) == DXGI_ERROR_NOT_FOUND)
            break;
        if (!adapter)
            continue;
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(adapter->GetDesc1(&description)))
            continue;
        // The WARP and basic-render drivers encode nothing on fixed function; the media path's adapter choice skips
        // them for the same reason.
        if ((description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
            continue;
        vendors.push_back(description.VendorId);
    }
    return true;
}

}  // namespace ce::devices
