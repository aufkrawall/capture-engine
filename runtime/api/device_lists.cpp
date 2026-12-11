// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The item half of the API 2.3 device lists: the min(capacity, total) fill, the id and name rules and the encoder
// table, over the providers common/platform/device_sources.h declares. runtime/desktop/device_enumeration.cpp answers
// those providers from Core Audio, Media Foundation and DXGI; runtime/api/runtime_devices.cpp is the C ABI face.
#include "runtime/api/device_lists.h"

#include <algorithm>
#include <cstddef>
#include <iterator>

#include "common/logging/logging.h"
#include "runtime/api/capi_text.h"

namespace {

using ce::devices::AdapterVendors;
using ce::devices::EncoderCodec;
using ce::devices::MediaFoundationEncoders;

// The codec numbers common/platform/device_sources.h carries are the C API's: a row's codec is its CE_ENCODER_CODEC_*
// value, and neither list can drift without this failing.
static_assert(static_cast<int32_t>(EncoderCodec::kH264) == CE_ENCODER_CODEC_H264, "kH264 is CE_ENCODER_CODEC_H264");
static_assert(static_cast<int32_t>(EncoderCodec::kHevc) == CE_ENCODER_CODEC_HEVC, "kHevc is CE_ENCODER_CODEC_HEVC");
static_assert(static_cast<int32_t>(EncoderCodec::kAv1) == CE_ENCODER_CODEC_AV1, "kAv1 is CE_ENCODER_CODEC_AV1");

// The contract every list shares: min(capacity, total) items filled in provider order, the total returned, and an
// entry whose id does not fit its field skipped instead of shortened. `fill` answers false for a skipped entry.
template <class Item, class Entry, class Fill>
uint32_t FillItems(const Entry* entries, size_t entryCount, Item* items, uint32_t capacity, Fill fill) {
    uint32_t total = 0;
    for (size_t index = 0; index < entryCount; ++index) {
        Item item{};
        if (!fill(entries[index], item))
            continue;
        if (total < capacity)
            items[total] = item;
        ++total;
    }
    return total;
}

template <class Item, class Entry, class Fill>
uint32_t FillItems(const std::vector<Entry>& entries, Item* items, uint32_t capacity, Fill fill) {
    return FillItems(entries.data(), entries.size(), items, capacity, fill);
}

// The PCI vendor ids the media path keys its hardware encoders on (mediaengine/engine/screen_grab_adapter.h). Repeated
// here because runtime/ may not include mediaengine/.
constexpr uint32_t kNvidiaVendorId = 0x10DE;
constexpr uint32_t kAmdVendorId = 0x1002;
constexpr uint32_t kIntelVendorId = 0x8086;

// The encoders this build offers, one row per encoder and codec. `id` is the FFmpeg encoder name a Video.encoder
// setting stores and the media path resolves by name (common/config/config.h,
// mediaengine/video/encoder_auto_select.cpp): tools/build/build_ffmpeg.py enables exactly h264_nvenc, hevc_nvenc,
// av1_nvenc, h264_amf, hevc_amf, av1_amf, h264_qsv, hevc_qsv, av1_qsv, vp9_qsv, h264_mf, hevc_mf, av1_mf, libaom_av1
// and libsvtav1, so a row outside that set would be a value no recording could start with. libx264 and libx265 are not
// enabled, so this build has no software H.264 or HEVC encoder; vp9_qsv is left out because ce_encoder_info_t has no
// VP9 codec and the recording pipeline offers no VP9 option; libaom_av1 is the still-image path (AVIF and HDR 4:4:4
// screenshots), not a recording encoder.
struct EncoderEntry {
    const char* id;        // the value a Video.encoder setting stores
    const char* name;      // the friendly name a page shows
    EncoderCodec codec;    // CE_ENCODER_CODEC_*, by the static_asserts above
    bool hardware;         // runs on a fixed-function encoder
    uint32_t vendor;       // the PCI vendor of that fixed function, 0 when the row is vendor-neutral
    bool mediaFoundation;  // the row needs an encoder transform Windows registered
};

constexpr EncoderEntry kEncoders[] = {
    {"h264_nvenc", "NVIDIA NVENC H.264", EncoderCodec::kH264, true, kNvidiaVendorId, false},
    {"hevc_nvenc", "NVIDIA NVENC HEVC", EncoderCodec::kHevc, true, kNvidiaVendorId, false},
    {"av1_nvenc", "NVIDIA NVENC AV1", EncoderCodec::kAv1, true, kNvidiaVendorId, false},
    {"h264_amf", "AMD AMF H.264", EncoderCodec::kH264, true, kAmdVendorId, false},
    {"hevc_amf", "AMD AMF HEVC", EncoderCodec::kHevc, true, kAmdVendorId, false},
    {"av1_amf", "AMD AMF AV1", EncoderCodec::kAv1, true, kAmdVendorId, false},
    {"h264_qsv", "Intel Quick Sync H.264", EncoderCodec::kH264, true, kIntelVendorId, false},
    {"hevc_qsv", "Intel Quick Sync HEVC", EncoderCodec::kHevc, true, kIntelVendorId, false},
    {"av1_qsv", "Intel Quick Sync AV1", EncoderCodec::kAv1, true, kIntelVendorId, false},
    // The Media Foundation wrapper is the vendor-neutral fallback: whether the transform it activates is fixed-function
    // depends on the installed driver, so the row is not reported as hardware and its answer is the registered
    // transform rather than a vendor.
    {"h264_mf", "Media Foundation H.264", EncoderCodec::kH264, false, 0, true},
    {"hevc_mf", "Media Foundation HEVC", EncoderCodec::kHevc, false, 0, true},
    {"av1_mf", "Media Foundation AV1", EncoderCodec::kAv1, false, 0, true},
    // SVT-AV1 is compiled into this build, so it needs neither an adapter nor an OS extension: the one row that is
    // available unconditionally.
    {"libsvtav1", "SVT-AV1 (software)", EncoderCodec::kAv1, false, 0, false},
};

bool HasVendor(const AdapterVendors& vendors, uint32_t vendor) {
    return std::find(vendors.begin(), vendors.end(), vendor) != vendors.end();
}

// Whether a vendor's GPU has this codec, as far as its driver says without opening an encoder: a driver that registered
// any encoder transform registered one per codec its GPU encodes, so a missing one is a no (AV1 on a GTX 1080). A driver
// that registered none says nothing, and the vendor alone answers.
bool DriverHasCodec(const MediaFoundationEncoders& registered, uint32_t vendor, EncoderCodec codec) {
    bool any = false;
    for (const MediaFoundationEncoders::Hardware& entry : registered.hardware) {
        if (entry.vendor != vendor)
            continue;
        if (entry.codec == codec)
            return true;
        any = true;
    }
    return !any;
}

// What the list may claim about one row. A fixed-function encoder needs an adapter of its vendor and no word against the
// codec from that vendor's driver; whether it really opens is what a recording start finds out
// (mediaengine/video/encoder_auto_select.cpp, and the promise include/cengine/cengine.h documents for available). A
// vendor-neutral row answers from the encoder transforms Windows
// registered, and a compiled-in encoder is always there.
bool RowAvailable(const EncoderEntry& entry, const AdapterVendors& vendors, const MediaFoundationEncoders& registered) {
    if (entry.vendor != 0)
        return HasVendor(vendors, entry.vendor) && DriverHasCodec(registered, entry.vendor, entry.codec);
    if (entry.mediaFoundation)
        return ce::devices::Registered(registered, entry.codec);
    return true;
}

}  // namespace

namespace ce::devices {

ce_status_t EnumerateAudioEndpoints(const AudioEndpointListing& listing, ce_audio_endpoint_info_t* items,
                                    uint32_t itemSize, uint32_t capacity, uint32_t* count) {
    if (itemSize != sizeof(ce_audio_endpoint_info_t) || !count || (!items && capacity != 0))
        return CE_E_INVALID_ARGUMENT;
    *count = 0;
    std::vector<AudioEndpoint> endpoints;
    if (!listing || !listing(endpoints)) {
        LogWarn("[Devices] ce_enumerate_audio_endpoints: Core Audio did not answer, so there is no list to report");
        return CE_E_INTERNAL;
    }
    const uint32_t total =
        FillItems(endpoints, items, capacity, [](const AudioEndpoint& endpoint, ce_audio_endpoint_info_t& item) {
            if (!ce::capi::CopyWholeField(endpoint.id, item.id, sizeof(item.id)))
                return false;
            ce::capi::CopyCutField(endpoint.name, item.name, sizeof(item.name));
            item.kind = endpoint.capture ? CE_AUDIO_ENDPOINT_CAPTURE : CE_AUDIO_ENDPOINT_RENDER;
            item.is_default = endpoint.isDefault ? 1u : 0u;
            return true;
        });
    if (total < endpoints.size()) {
        LogWarn("[Devices] ce_enumerate_audio_endpoints: %zu of %zu endpoint id(s) do not fit id[%zu] and are "
                "skipped",
                endpoints.size() - total, endpoints.size(), sizeof(ce_audio_endpoint_info_t::id));
    }
    *count = total;
    LogDebug("[Devices] ce_enumerate_audio_endpoints: %u endpoint(s)", total);
    return CE_OK;
}

ce_status_t EnumerateCameras(const CameraListing& listing, ce_camera_info_t* items, uint32_t itemSize,
                             uint32_t capacity, uint32_t* count) {
    if (itemSize != sizeof(ce_camera_info_t) || !count || (!items && capacity != 0))
        return CE_E_INVALID_ARGUMENT;
    *count = 0;
    std::vector<Camera> cameras;
    if (!listing || !listing(cameras)) {
        LogWarn("[Devices] ce_enumerate_cameras: Media Foundation did not answer, so there is no list to report");
        return CE_E_INTERNAL;
    }
    const uint32_t total = FillItems(cameras, items, capacity, [](const Camera& camera, ce_camera_info_t& item) {
        if (!ce::capi::CopyWholeField(camera.id, item.id, sizeof(item.id)))
            return false;
        ce::capi::CopyCutField(camera.name, item.name, sizeof(item.name));
        item.is_default = camera.isDefault ? 1u : 0u;
        return true;
    });
    if (total < cameras.size()) {
        LogWarn("[Devices] ce_enumerate_cameras: %zu of %zu camera id(s) do not fit id[%zu] and are skipped",
                cameras.size() - total, cameras.size(), sizeof(ce_camera_info_t::id));
    }
    *count = total;
    LogDebug("[Devices] ce_enumerate_cameras: %u camera(s)", total);
    return CE_OK;
}

ce_status_t EnumerateEncoders(const AdapterVendorListing& adapters,
                              const MediaFoundationEncoderListing& mediaFoundation, ce_encoder_info_t* items,
                              uint32_t itemSize, uint32_t capacity, uint32_t* count) {
    if (itemSize != sizeof(ce_encoder_info_t) || !count || (!items && capacity != 0))
        return CE_E_INVALID_ARGUMENT;
    *count = 0;
    // One adapter read and one transform read answer for every row that needs them, not one per row.
    AdapterVendors vendors;
    if (!adapters || !adapters(vendors)) {
        // A machine without a DXGI factory (no COM, no adapter enumeration, a driver that cannot answer) has no vendor
        // to report, but the vendor-neutral rows do not depend on that read at all. CE_E_INTERNAL for the whole table
        // would hide the encoders Windows itself provides, so the fixed-function rows report unavailable and every
        // other row keeps its own answer.
        vendors.clear();
        LogWarn("[Devices] ce_enumerate_encoders: the adapter list could not be read, so the fixed-function encoders "
                "report unavailable");
    }
    MediaFoundationEncoders registered;
    if (!mediaFoundation || !mediaFoundation(registered)) {
        registered = MediaFoundationEncoders{};
        LogWarn("[Devices] ce_enumerate_encoders: the Media Foundation encoder transforms could not be read, so the "
                "Media Foundation rows report unavailable");
    }
    uint32_t available = 0;
    const uint32_t total =
        FillItems(kEncoders, std::size(kEncoders), items, capacity,
                  [&vendors, &registered, &available](const EncoderEntry& entry, ce_encoder_info_t& item) {
                      if (!ce::capi::CopyWholeField(entry.id, item.id, sizeof(item.id)))
                          return false;
                      ce::capi::CopyCutField(entry.name, item.name, sizeof(item.name));
                      item.codec = static_cast<int32_t>(entry.codec);
                      item.hardware = entry.hardware ? 1u : 0u;
                      // An unavailable encoder stays in the list with available 0: a page shows the option and why it
                      // is off, which an absent row could not.
                      item.available = RowAvailable(entry, vendors, registered) ? 1u : 0u;
                      available += item.available;
                      return true;
                  });
    *count = total;
    LogDebug("[Devices] ce_enumerate_encoders: %u of %u encoder(s) available", available, total);
    return CE_OK;
}

// The C ABI's lists over the machine's own devices.
ce_status_t EnumerateAudioEndpoints(ce_audio_endpoint_info_t* items, uint32_t itemSize, uint32_t capacity,
                                    uint32_t* count) {
    return EnumerateAudioEndpoints(AudioEndpointListing(&ListAudioEndpoints), items, itemSize, capacity, count);
}

ce_status_t EnumerateCameras(ce_camera_info_t* items, uint32_t itemSize, uint32_t capacity, uint32_t* count) {
    return EnumerateCameras(CameraListing(&ListCameras), items, itemSize, capacity, count);
}

ce_status_t EnumerateEncoders(ce_encoder_info_t* items, uint32_t itemSize, uint32_t capacity, uint32_t* count) {
    return EnumerateEncoders(AdapterVendorListing(&ListAdapterVendors),
                             MediaFoundationEncoderListing(&ListMediaFoundationEncoders), items, itemSize, capacity,
                             count);
}

}  // namespace ce::devices
