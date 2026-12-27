#pragma once

#include <array>
#include <cstdint>

#include "common/ipc/shared_defs.h"

// Several hooked processes see a recording, and the session's source can change at any moment. What media reads of the
// source - the handles of its textures and fence, their size, and the frames made of them - is therefore written by one
// process at a time, which is the source for as long as it writes. A game that loses the place meanwhile finishes its
// writing first, so its handles never end up under the next one's transport generation.

namespace ce::producer {

// The textures frames are made of. They go out together with everything needed to read them.
struct Transport {
    std::array<uint64_t, SHARED_TEXTURE_SLOT_COUNT> textures{};  // handles; 0: none
    uint64_t fence = 0;
    FrameGeometry geometry;
    // The textures are media's own (EncoderTextures), which the producer imported.
    bool encoderTextures = false;
    // Which producer wants to render into such textures, now or from now on (EncoderTextures::Producer); 0: it does not.
    uint64_t wantsEncoderTextures = 0;
};

enum class Refusal : uint8_t {
    kNone,
    kNotTheSource,  // SharedMemoryLayout::MayProduceFrames
    kOtherWriter,   // the previous source has not finished
};

// What a process that may write does about a source that is missing.
enum class VacantPlace : uint8_t {
    kTake,   // it has a frame to record, and becomes the source
    kLeave,  // it only prepares: a game in the background would be recorded where the desktop is meant
};

// The right to write, held for the lifetime of the object where it is granted. It never waits.
class Turn {
public:
    Turn(SharedMemoryLayout& shm, uint32_t pid, VacantPlace vacant = VacantPlace::kTake) : shm_(shm), pid_(pid) {
        if (!shm.frameRing.TryBeginWrite(pid)) {
            refusal_ = Refusal::kOtherWriter;
            return;
        }
        // Asked with the turn held: a new source finds nothing of the old one behind its own.
        if (vacant == VacantPlace::kTake)
            source_ = shm.TakeProduction(pid);
        if (vacant == VacantPlace::kTake ? !source_ : !shm.MayProduceFrames(pid)) {
            shm.frameRing.EndWrite();
            refusal_ = Refusal::kNotTheSource;
        }
    }
    ~Turn() {
        if (refusal_ == Refusal::kNone)
            shm_.frameRing.EndWrite();
    }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;

    explicit operator bool() const {
        return refusal_ == Refusal::kNone;
    }
    Refusal WhyNot() const {
        return refusal_;
    }
    uint32_t Attachment() const {
        return source_.attachment;
    }

    // Starts a new set of textures and returns its generation. Frames of the one before are not read any more from here
    // on, so it comes before the old handles are closed: Windows hands their values out again.
    uint32_t BeginTransport() {
        return shm_.BeginTransportGeneration(pid_);
    }

    // Of the generation in place.
    void WriteTransport(const Transport& transport) {
        for (int slot = 0; slot < SHARED_TEXTURE_SLOT_COUNT; ++slot)
            shm_.SetSharedHandle(slot, transport.textures[static_cast<size_t>(slot)]);
        // Every generation has one fence beside its handles. The encoder also keeps its own
        // copy for direct imports, whose lifetime can end while a frame is still in the ring.
        shm_.SetFenceShareHandle(transport.fence);
        if (transport.encoderTextures)
            shm_.encoderTextures.SetFenceHandle(transport.fence);
        shm_.encoderTextures.Use(transport.encoderTextures ? static_cast<uint32_t>(shm_.GetTransportGeneration()) : 0);
        shm_.SetWidth(transport.geometry.width);
        shm_.SetHeight(transport.geometry.height);
        shm_.SetFormat(transport.geometry.format);
        shm_.PublishAdapter(pid_, transport.geometry.adapterLuidLow, transport.geometry.adapterLuidHigh);
        shm_.encoderTextures.Want(transport.wantsEncoderTextures);  // of this size and format, so last
    }

private:
    SharedMemoryLayout& shm_;
    const uint32_t pid_;
    SourceClaim source_;
    Refusal refusal_ = Refusal::kNone;
};

// Hands over a complete set of textures. Returns its generation, which every frame made of them carries, or 0 when
// nothing was written.
inline uint32_t PublishTransport(SharedMemoryLayout& shm, uint32_t pid, const Transport& transport,
                                 Refusal* refusal = nullptr, VacantPlace vacant = VacantPlace::kTake) {
    Turn turn(shm, pid, vacant);
    if (refusal)
        *refusal = turn.WhyNot();
    if (!turn)
        return 0;
    const uint32_t generation = turn.BeginTransport();
    turn.WriteTransport(transport);
    return generation;
}

}  // namespace ce::producer
