// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/api/monitor_list.h"

#include "common/logging/logging.h"
#include "runtime/api/capi_text.h"

namespace ce::capi {

ce_status_t EnumerateMonitors(const MonitorListing& listing, ce_monitor_info_t* items, uint32_t itemSize,
                              uint32_t capacity, uint32_t* count) {
    if (itemSize != sizeof(ce_monitor_info_t) || !count || (!items && capacity != 0))
        return CE_E_INVALID_ARGUMENT;
    uint32_t total = 0;
    for (const ce::monitor_selection::MonitorInfo& monitor : listing()) {
        ce_monitor_info_t info{};
        if (!CopyWholeField(monitor.id, info.id, sizeof(info.id))) {
            LogWarn("[CApi] ce_enumerate_monitors: a monitor id of %zu bytes does not fit and is skipped",
                    monitor.id.size());
            continue;
        }
        CopyCutField(monitor.name, info.name, sizeof(info.name));
        info.left = monitor.desktopRect.left;
        info.top = monitor.desktopRect.top;
        info.right = monitor.desktopRect.right;
        info.bottom = monitor.desktopRect.bottom;
        info.primary = monitor.primary ? 1u : 0u;
        if (total < capacity)
            items[total] = info;
        ++total;
    }
    *count = total;
    return CE_OK;
}

}  // namespace ce::capi
