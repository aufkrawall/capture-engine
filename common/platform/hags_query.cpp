#include "hags_query.h"
#include "secure_dll_loading.h"

namespace ce::gpu_scheduling {
namespace {

using KmtHandle = UINT;

struct KmtOpenAdapterFromLuid {
    LUID adapterLuid;
    KmtHandle adapter;
};

struct KmtCloseAdapter {
    KmtHandle adapter;
};

struct KmtQueryAdapterInfo {
    KmtHandle adapter;
    UINT type;
    void* privateData;
    UINT privateDataSize;
};

union Wddm27Caps {
    struct {
        UINT hwSchSupported : 1;
        UINT hwSchEnabled : 1;
        UINT hwSchEnabledByDefault : 1;
        UINT independentVidPnVSyncControl : 1;
        UINT reserved : 28;
    } bits;
    UINT value;
};

union Wddm29Caps {
    struct {
        UINT hwSchSupportState : 2;
        UINT hwSchEnabled : 1;
        UINT selfRefreshMemorySupported : 1;
        UINT reserved : 28;
    } bits;
    UINT value;
};

constexpr UINT kQueryWddm27Caps = 70;
constexpr UINT kQueryWddm29Caps = 75;

using OpenAdapterFn = LONG(WINAPI*)(KmtOpenAdapterFromLuid*);
using QueryAdapterInfoFn = LONG(WINAPI*)(KmtQueryAdapterInfo*);
using CloseAdapterFn = LONG(WINAPI*)(KmtCloseAdapter*);

static_assert(sizeof(Wddm27Caps) == sizeof(UINT));
static_assert(sizeof(Wddm29Caps) == sizeof(UINT));

HagsSupportState DecodeSupportState(UINT value) {
    switch (value) {
        case 0:
            return HagsSupportState::kUnsupported;
        case 1:
            return HagsSupportState::kExperimental;
        case 2:
            return HagsSupportState::kStable;
        case 3:
            return HagsSupportState::kAlwaysOn;
        default:
            return HagsSupportState::kUnknown;
    }
}

}  // namespace

HagsQuery QueryHags(const LUID& luid) {
    HagsQuery query;
    HMODULE gdi32 = GetModuleHandleW(L"gdi32.dll");
    if (!gdi32) {
        gdi32 = ce::security::LoadSystemLibrary(L"gdi32.dll");
    }
    auto openAdapter =
        gdi32 ? reinterpret_cast<OpenAdapterFn>(GetProcAddress(gdi32, "D3DKMTOpenAdapterFromLuid")) : nullptr;
    auto queryAdapter =
        gdi32 ? reinterpret_cast<QueryAdapterInfoFn>(GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo")) : nullptr;
    auto closeAdapter = gdi32 ? reinterpret_cast<CloseAdapterFn>(GetProcAddress(gdi32, "D3DKMTCloseAdapter")) : nullptr;
    if (!openAdapter || !queryAdapter || !closeAdapter) {
        query.openStatus = static_cast<LONG>(ERROR_PROC_NOT_FOUND);
        return query;
    }

    KmtOpenAdapterFromLuid open{};
    open.adapterLuid = luid;
    query.openStatus = openAdapter(&open);
    if (query.openStatus < 0 || open.adapter == 0) {
        return query;
    }

    Wddm27Caps caps27{};
    KmtQueryAdapterInfo info{};
    info.adapter = open.adapter;
    info.type = kQueryWddm27Caps;
    info.privateData = &caps27;
    info.privateDataSize = sizeof(caps27);
    query.caps27Status = queryAdapter(&info);
    if (query.caps27Status >= 0) {
        query.status.querySucceeded = true;
        query.status.supported = caps27.bits.hwSchSupported != 0;
        query.status.enabled = caps27.bits.hwSchEnabled != 0;
        query.status.enabledByDefault = caps27.bits.hwSchEnabledByDefault != 0;
        query.status.supportState = query.status.supported ? HagsSupportState::kStable : HagsSupportState::kUnsupported;

        Wddm29Caps caps29{};
        info.type = kQueryWddm29Caps;
        info.privateData = &caps29;
        info.privateDataSize = sizeof(caps29);
        query.caps29Status = queryAdapter(&info);
        if (query.caps29Status >= 0) {
            query.status.enabled = caps29.bits.hwSchEnabled != 0;
            query.status.supportState = DecodeSupportState(caps29.bits.hwSchSupportState);
            query.status.supported = query.status.supportState != HagsSupportState::kUnsupported;
        }
    }

    KmtCloseAdapter close{open.adapter};
    query.closeStatus = closeAdapter(&close);
    return query;
}

}  // namespace ce::gpu_scheduling
