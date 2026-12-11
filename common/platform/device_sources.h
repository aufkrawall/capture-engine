// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The machine's devices as the OS queries report them, in the records the C ABI's item structs are filled from: an
// audio endpoint, a camera, the adapter vendor ids and the encoder transforms Windows has registered.
//
// This is the narrow interface between the two halves of the API 2.3 device lists, and it sits in common/platform
// because that is the only place the two halves may meet: runtime/api may include runtime/api/, include/cengine/,
// runtime/core/core.h, common/logging/ and common/platform/, while runtime/ outside runtime/core/ and runtime/api/ may
// include only its own subsystem and common/ (tools/module_boundaries.json). So the item fill and the encoder table
// are in runtime/api/device_lists.cpp, which may name a ce_* type, the OS answers are in
// runtime/desktop/device_enumeration.cpp, which may not, and this header names neither.

#include <cstdint>
#include <string>
#include <vector>

namespace ce::devices {

// One audio endpoint as Core Audio reports it. `id` is IMMDevice::GetId, which is the string [SystemAudio] device=
// and [Microphone] device= store: the capture path hands it back to IMMDeviceEnumerator::GetDevice, and only falls
// back to matching the friendly name when that lookup fails (mediaengine/audio/audio_capture.cpp).
struct AudioEndpoint {
    std::string id;
    std::string name;      // PKEY_Device_FriendlyName, e.g. "Microphone (USB Audio)"
    bool capture = false;  // true: what the desktop records ([Microphone]); false: what it plays ([SystemAudio])
    bool isDefault = false;
};

// One video-capture device as Media Foundation reports it. `id` is
// MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, which a face-camera setting accepts next to the friendly
// name (mediaengine/video/face_camera_capture.cpp).
struct Camera {
    std::string id;
    std::string name;  // MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME
    bool isDefault = false;
};

// The PCI vendor ids of the machine's DXGI adapters, software adapters left out.
using AdapterVendors = std::vector<uint32_t>;

// The codec families the encoder list offers. The numbers are the C API's CE_ENCODER_CODEC_* values (API 2.3), written
// out here because common/ may not include include/cengine/; runtime/api/device_lists.cpp static_asserts the mapping
// so the two lists cannot drift.
enum class EncoderCodec : int32_t { kH264 = 1, kHevc = 2, kAv1 = 3 };

// Which Media Foundation video encoders Windows has registered: the transforms MFTEnumEx reports for the video encoder
// category filtered by the codec's output subtype. Windows 10 and 11 ship the H.264 encoder MFT, HEVC arrives with the
// HEVC Video Extensions and AV1 with the AV1 Video Extension, so a machine without them has no such encoder at all.
//
// `hardware` holds the transforms a graphics driver registered for its own fixed-function encoder, by the PCI vendor the
// transform names: a driver registers one per codec its GPU encodes, so this tells a GPU that encodes AV1 from an older
// one of the same vendor without opening an encoder.
struct MediaFoundationEncoders {
    struct Hardware {
        uint32_t vendor = 0;
        EncoderCodec codec = EncoderCodec::kH264;
    };
    bool h264 = false;
    bool hevc = false;
    bool av1 = false;
    std::vector<Hardware> hardware{};
};

// The flag of one codec.
inline bool Registered(const MediaFoundationEncoders& encoders, EncoderCodec codec) {
    switch (codec) {
        case EncoderCodec::kH264:
            return encoders.h264;
        case EncoderCodec::kHevc:
            return encoders.hevc;
        case EncoderCodec::kAv1:
            return encoders.av1;
    }
    return false;
}

// The OS side. Each query scopes what it needs on the calling thread (a COM apartment per call, Media Foundation
// startup) and releases it before returning, so a caller on any thread may ask without having initialised anything.
// False means the query could not run at all, which is not the same answer as an empty result.
bool ListAudioEndpoints(std::vector<AudioEndpoint>& endpoints);
bool ListCameras(std::vector<Camera>& cameras);
bool ListAdapterVendors(AdapterVendors& vendors);
bool ListMediaFoundationEncoders(MediaFoundationEncoders& encoders);

}  // namespace ce::devices
