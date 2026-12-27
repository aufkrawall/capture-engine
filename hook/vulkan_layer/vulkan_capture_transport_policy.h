#pragma once

// Which cached shared-texture entry may carry the Vulkan layer's capture
// transport to media, and what republishing it for a new host must do.
//
// A cached entry is one of two kinds:
//  - a layer-owned transport (IPC relay textures, or Vulkan-native NT
//    textures): the layer created the shared handles, so any media process
//    can open them;
//  - an import of media's encoder KMT textures (DXVK zero-copy adoption):
//    the textures belong to the media process that published them. Its
//    textureHandles stay null because media already owns the textures, and
//    it has no relay, so frames are signaled on the exported timeline fence.
//
// An import is the transport only while media's textures are in use by its
// generation (EncoderTextures::IsUsedBy).
// Handing it to anything else - a replacement media host, or a rebuilt
// capture that is not adopting right now - published null texture handles
// and a relay fence nobody signals any more.

#include <atomic>
#include <cstdint>

#include "common/ipc/shared_defs.h"

namespace ce::vulkan_capture_transport {

enum class HostRepublish {
    Published,  // the current transport was handed to the new host
    Rebuild,    // the transport cannot be republished; build a new one
    Retry,      // a lock was contended; try again on the next present
};

struct HostRepublishInput {
    bool locksHeld = false;
    bool stateCurrent = false;  // initialized capture state for this swapchain
    bool entryFound = false;    // valid cached entry matching that state
    bool entryIsEncoderTextureImport = false;
    bool entryHandlesComplete = false;  // every handle it would publish is non-null
};

inline HostRepublish DecideHostRepublish(const HostRepublishInput& input) {
    if (!input.locksHeld)
        return HostRepublish::Retry;
    if (!input.stateCurrent || !input.entryFound || input.entryIsEncoderTextureImport || !input.entryHandlesComplete) {
        return HostRepublish::Rebuild;
    }
    return HostRepublish::Published;
}

// A rebuild must not find the current state still "initialized": capture
// initialization treats an unchanged initialized state as current and returns
// before publishing anything.
inline bool RebuildInvalidatesCurrentState(const HostRepublishInput& input) {
    return input.locksHeld && input.stateCurrent && DecideHostRepublish(input) == HostRepublish::Rebuild;
}

// Whether a cached entry may serve a capture that is not adopting media's
// encoder textures. A valid import that is found here is stale and must be
// retired so the capture gets a layer-owned transport.
inline bool CanServeUnadoptedTransport(bool valid, bool encoderTextureImport) {
    return valid && !encoderTextureImport;
}

// Only the IPC relay signals the relay's fence; every other transport
// (including an adopted import) is signaled on the exported timeline fence.
inline bool PublishesRelayFence(bool entryHasIpcRelay, bool relayFenceAvailable) {
    return entryHasIpcRelay && relayFenceAvailable;
}

// Whether the textures of a swapchain are the ones media reads, and when they are to be handed over again: another game or
// another device of this process has put its own in their place, or they were refused. Once for each time: a handover that
// has to rebuild waits for old leases, which can take until the next recording, and the capture path retries that. Asking
// again with every present would start a capture every time.
class SwapchainTransport {
public:
    void Published(uint32_t generation) {
        generation_.store(generation, std::memory_order_release);
    }
    // The session follows another game, or somebody else was writing.
    void Refused() {
        refusals_.fetch_add(1, std::memory_order_acq_rel);
        generation_.store(kRefused, std::memory_order_release);
    }

    // Asked with each present of the swapchain that shows the game.
    bool HandoverDue(const SharedMemoryLayout& shm, uint32_t pid) {
        const uint32_t own = generation_.load(std::memory_order_acquire);
        uint64_t because = 0;
        if (own == kRefused) {
            // What is in place need not have changed since then, so each refusal has a number of its own.
            if (shm.MayProduceFrames(pid))
                because = (1ull << 32) | refusals_.load(std::memory_order_acquire);
        } else if (own != 0 && !shm.TransportInPlace(pid, own)) {
            // Two games that nobody records would take the place from each other with every present.
            if (shm.SpeaksForSource(pid) || shm.InjectVideoWantedFrom(pid))
                because = static_cast<uint32_t>(shm.GetTransportGeneration());
        }
        return because != 0 && handled_.exchange(because, std::memory_order_acq_rel) != because;
    }

private:
    static constexpr uint32_t kRefused = UINT32_MAX;
    std::atomic<uint32_t> generation_{0};  // 0: none has been handed over yet
    std::atomic<uint32_t> refusals_{0};
    std::atomic<uint64_t> handled_{0};
};

}  // namespace ce::vulkan_capture_transport
