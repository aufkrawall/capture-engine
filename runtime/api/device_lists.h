// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The item half of the API 2.3 device lists: the argument checks, the min(capacity, total) fill with the total always
// in *count, an id that is skipped rather than cut, a name cut at a UTF-8 character boundary, and the encoder table.
// Every OS query is a provider the caller injects, so the contract is tested without an audio device, a camera or a
// GPU, the way ce_enumerate_monitors is tested through monitor_list.h. The records and the provider declarations are
// in common/platform/device_sources.h, the answers in runtime/desktop/device_enumeration.cpp.
//
// This is the half that may name a ce_* type: runtime/api may include include/cengine/ and common/platform/
// (tools/module_boundaries.json), runtime/ outside runtime/core/ and runtime/api/ may not. That is also why
// runtime/core/core.h carries no device declaration - runtime/desktop could not include it.

#include "common/platform/device_sources.h"
#include "include/cengine/cengine.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace ce::devices {

// One provider per answer a list needs. False means the query could not run at all, which is deliberately not the same
// answer as an empty list, which means "this machine has none": for the endpoints and the cameras the entry point
// turns it into CE_E_INTERNAL so a page can tell "no device" from "could not read the list". The encoder list answers
// either way, taking only the rows that depend on the failed read down with it.
using AudioEndpointListing = std::function<bool(std::vector<AudioEndpoint>&)>;
using CameraListing = std::function<bool(std::vector<Camera>&)>;
using AdapterVendorListing = std::function<bool(AdapterVendors&)>;
using MediaFoundationEncoderListing = std::function<bool(MediaFoundationEncoders&)>;

// The three lists over injected providers. `items`, `itemSize`, `capacity` and `count` carry the C ABI's arguments
// unchanged; the providers run only after the arguments were accepted.
ce_status_t EnumerateAudioEndpoints(const AudioEndpointListing& listing, ce_audio_endpoint_info_t* items,
                                    uint32_t itemSize, uint32_t capacity, uint32_t* count);
ce_status_t EnumerateCameras(const CameraListing& listing, ce_camera_info_t* items, uint32_t itemSize,
                             uint32_t capacity, uint32_t* count);
// The table is static, so this answers CE_OK and the whole list as soon as the arguments were accepted: a failed
// adapter read or a missing Media Foundation makes its own rows report unavailable instead of failing the call.
ce_status_t EnumerateEncoders(const AdapterVendorListing& adapters,
                              const MediaFoundationEncoderListing& mediaFoundation, ce_encoder_info_t* items,
                              uint32_t itemSize, uint32_t capacity, uint32_t* count);

// The same three over the machine's own devices: what the C ABI calls (runtime/api/runtime_devices.cpp).
ce_status_t EnumerateAudioEndpoints(ce_audio_endpoint_info_t* items, uint32_t itemSize, uint32_t capacity,
                                    uint32_t* count);
ce_status_t EnumerateCameras(ce_camera_info_t* items, uint32_t itemSize, uint32_t capacity, uint32_t* count);
ce_status_t EnumerateEncoders(ce_encoder_info_t* items, uint32_t itemSize, uint32_t capacity, uint32_t* count);

}  // namespace ce::devices
