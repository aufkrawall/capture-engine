// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// ce_enumerate_audio_endpoints / _cameras / _encoders: the device lists a settings page offers (API 2.3). The
// item_size/capacity/count contract and the encoder table live in runtime/api/device_lists.cpp and the Core Audio,
// Media Foundation and DXGI queries behind them in runtime/desktop/device_enumeration.cpp, which this module reaches
// through common/platform/device_sources.h (tools/module_boundaries.json); this file is the C ABI face only.
#include "include/cengine/cengine.h"

#include "runtime/api/device_lists.h"
#include "runtime/api/runtime_handle.h"

extern "C" ce_status_t ce_enumerate_audio_endpoints(ce_audio_endpoint_info_t* items, uint32_t item_size,
                                                    uint32_t capacity, uint32_t* count) {
    return ce::capi::RunGuarded("ce_enumerate_audio_endpoints", [&]() -> ce_status_t {
        return ce::devices::EnumerateAudioEndpoints(items, item_size, capacity, count);
    });
}

extern "C" ce_status_t ce_enumerate_cameras(ce_camera_info_t* items, uint32_t item_size, uint32_t capacity,
                                            uint32_t* count) {
    return ce::capi::RunGuarded("ce_enumerate_cameras", [&]() -> ce_status_t {
        return ce::devices::EnumerateCameras(items, item_size, capacity, count);
    });
}

extern "C" ce_status_t ce_enumerate_encoders(ce_encoder_info_t* items, uint32_t item_size, uint32_t capacity,
                                             uint32_t* count) {
    return ce::capi::RunGuarded("ce_enumerate_encoders", [&]() -> ce_status_t {
        return ce::devices::EnumerateEncoders(items, item_size, capacity, count);
    });
}
