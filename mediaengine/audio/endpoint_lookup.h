#pragma once

#include <mmdeviceapi.h>

#include <optional>
#include <string>

// From the `device` text of an audio source (common/config/audio_device_selector.h) to the Windows endpoint it means
// right now. Every part of the engine that opens an endpoint asks here, so capture, format probe and delay measurement
// always mean the same device. COM must be initialized on the calling thread.

namespace ce::audio {

// The active endpoint `selector` means for `flow`, with a reference the caller owns, or null when there is none.
IMMDevice* FindEndpoint(IMMDeviceEnumerator* enumerator, const std::string& selector, EDataFlow flow);

// The Windows default role a selector follows; empty when it names one device.
std::optional<ERole> FollowedRole(const std::string& selector);

// The name Windows shows for an endpoint, UTF-8; empty when unreadable.
std::string EndpointFriendlyName(IMMDevice* device);

// The endpoint's id, UTF-8; empty when there is none.
std::string EndpointId(IMMDevice* device);

}  // namespace ce::audio
