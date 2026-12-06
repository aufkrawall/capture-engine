// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// ce_runtime_get_target / ce_runtime_get_recent_targets: the hooked target (llm-wiki/library/03 "Status"). The engine
// samples it on its own thread; these entry points only copy what the caller's extent covers.
#include "include/cengine/cengine.h"

#include "runtime/api/capi_extent.h"
#include "runtime/api/runtime_handle.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace ce::capi {
namespace {

// The smallest extent that carries the identity of a target: struct_size and pid.
constexpr uint32_t kMinimumTargetExtent = static_cast<uint32_t>(offsetof(ce_target_info_t, pid) + sizeof(uint32_t));

bool ValidTargetOut(const ce_target_info_t* out) {
    return out && out->struct_size >= kMinimumTargetExtent;
}

// Copies a sample into the caller's struct, field by field within `extent`. struct_size and every field beyond the
// extent are left exactly as the caller had them.
void FillTarget(ce_target_info_t& info, uint32_t extent, const ce::engine::TargetSnapshot& target) {
    StoreWithin(&info, extent, &ce_target_info_t::pid, target.pid);
    StoreTextWithin(&info, extent, &ce_target_info_t::process_name, target.processName);
    StoreTextWithin(&info, extent, &ce_target_info_t::profile_name, target.profileName);
    StoreWithin(&info, extent, &ce_target_info_t::graphics_api, target.graphicsApi);
    StoreWithin(&info, extent, &ce_target_info_t::fg_kind, target.fgKind);
    StoreWithin(&info, extent, &ce_target_info_t::fg_factor, target.fgFactor);
    StoreWithin(&info, extent, &ce_target_info_t::fps_milli, target.fpsMilli);
    StoreWithin(&info, extent, &ce_target_info_t::injected, target.injected ? 1u : 0u);
    StoreWithin(&info, extent, &ce_target_info_t::overlay_visible, target.overlayVisible ? 1u : 0u);
    StoreWithin(&info, extent, &ce_target_info_t::benchmark_active, target.benchmarkActive ? 1u : 0u);
}

// One read of the recent-target ring: the caller's array, the stride between its items and the part of each item this
// build fills. The runtime hands the entries over one at a time, so nothing is staged on this entry point's stack.
struct RecentTargetWriter {
    ce_target_info_t* items = nullptr;
    uint32_t itemSize = 0;  // the caller's stride, in bytes
    uint32_t extent = 0;    // the fields of each item this build writes
};

// Writes one entry at the caller's stride. An item that is not the caller's own struct would not be aligned, which is
// why the entry point refuses such a stride instead of writing through it.
void WriteRecentTarget(uint32_t index, const ce::engine::TargetSnapshot& target, void* context) {
    const auto& writer = *static_cast<const RecentTargetWriter*>(context);
    unsigned char* item =
        reinterpret_cast<unsigned char*>(writer.items) + static_cast<size_t>(index) * writer.itemSize;
    FillTarget(*reinterpret_cast<ce_target_info_t*>(item), writer.extent, target);
}

}  // namespace
}  // namespace ce::capi

extern "C" ce_status_t ce_runtime_get_target(const ce_runtime_t* runtime, ce_target_info_t* out) {
    return ce::capi::RunGuarded("ce_runtime_get_target", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_runtime_get_target");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        if (!ce::capi::ValidTargetOut(out))
            return CE_E_INVALID_ARGUMENT;
        ce::engine::TargetSnapshot target;
        // Nothing hooked leaves the struct untouched: an empty target would be indistinguishable from a process
        // without a name.
        if (!live->engine->Target(target))
            return CE_E_NOT_FOUND;
        ce::capi::FillTarget(*out, out->struct_size, target);
        return CE_OK;
    });
}

extern "C" ce_status_t ce_runtime_get_recent_targets(const ce_runtime_t* runtime, ce_target_info_t* items,
                                                     uint32_t item_size, uint32_t capacity, uint32_t* count) {
    return ce::capi::RunGuarded("ce_runtime_get_recent_targets", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_runtime_get_recent_targets");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        // item_size is the caller's stride: that of a longer struct from a later client is accepted, while an item that
        // is not a whole number of aligned structs would put every field after the first out of alignment.
        if (!count || item_size < sizeof(ce_target_info_t) ||
            item_size % static_cast<uint32_t>(alignof(ce_target_info_t)) != 0 || (!items && capacity != 0))
            return CE_E_INVALID_ARGUMENT;
        const uint32_t extent = (std::min)(item_size, static_cast<uint32_t>(sizeof(ce_target_info_t)));
        const uint32_t wanted = (std::min)(capacity, ce::engine::kRecentTargetCapacity);
        // The visitor reads the writer through its void* context, which cannot carry const away: the struct is
        // written once here and only read by the visitor.
        ce::capi::RecentTargetWriter writer{items, item_size, extent};
        live->engine->VisitRecentTargets(items ? &ce::capi::WriteRecentTarget : nullptr, items ? &writer : nullptr,
                                         items ? wanted : 0, count);
        return CE_OK;
    });
}
