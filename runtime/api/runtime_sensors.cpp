// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "include/cengine/cengine.h"

#include "runtime/api/capi_text.h"
#include "runtime/api/runtime_handle.h"

extern "C" ce_status_t ce_sensors_read_times(ce_runtime_t* runtime, char* json, size_t capacity, size_t* needed) {
    return ce::capi::RunGuarded("ce_sensors_read_times", [&]() -> ce_status_t {
        if (!ce::capi::ResolveRuntime(runtime, "ce_sensors_read_times"))
            return CE_E_INVALID_ARGUMENT;
        return ce::capi::WriteJsonDocument(ce::engine::SensorReadTimesJson(), json, capacity, needed);
    });
}
