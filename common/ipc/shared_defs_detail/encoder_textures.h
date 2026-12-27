#pragma once

#include <atomic>
#include <cstdint>

#include "abi_constants_and_config.h"

// Textures that media makes for a producer to render into, so that nothing has to be copied: the Vulkan layer imports
// them for DXVK by their KMT handles.

#pragma pack(push, 8)

struct EncoderTextures {
private:
    std::atomic<uint64_t>
        textureHandles_[ENCODER_TEXTURE_SLOT_COUNT]{};  // NT handles from D3D11 CreateSharedHandle
    std::atomic<uint64_t>
        kmtTextureHandles_[ENCODER_TEXTURE_SLOT_COUNT]{};  // KMT handles from IDXGIResource::GetSharedHandle
    std::atomic<uint64_t> fenceHandle_{0};  // producer timeline, written only by the capture layer
    std::atomic<uint64_t> wantedBy_{0};
    std::atomic<uint32_t> usedBy_{0};
    std::atomic<uint64_t> kmtAdapterKey_{0};
    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::atomic<uint32_t> format_{0};

public:
    // A producer among those of all processes: `number` tells the capture devices of one process apart and is not 0.
    static uint64_t Producer(uint32_t pid, uint32_t number) {
        return (static_cast<uint64_t>(pid) << 32) | number;
    }

    // Which producer asks for textures of media to render into instead of its own; 0: none. It asks while it has the turn
    // to write (producer_turn.h). It can give up at any time, since that touches nobody else's request.
    void Want(uint64_t producer) {
        if (wantedBy_.load(std::memory_order_acquire) != producer)
            wantedBy_.store(producer, std::memory_order_release);
    }
    void GiveUp(uint64_t producer) {
        wantedBy_.compare_exchange_strong(producer, 0, std::memory_order_acq_rel);
    }
    bool Wanted() const {
        return wantedBy_.load(std::memory_order_acquire) != 0;
    }

    // The transport generation that consists of them; 0: the producer hands over its own textures. Frames of that
    // generation, and of no other, have their fence here. Written with the turn; a producer that goes away ends its own
    // use, not that of the one that has published since.
    void Use(uint32_t generation) {
        usedBy_.store(generation, std::memory_order_release);
    }
    bool EndUse(uint32_t generation) {
        return generation != 0 && usedBy_.compare_exchange_strong(generation, 0, std::memory_order_acq_rel);
    }
    bool IsUsedBy(uint32_t generation) const {
        return generation != 0 && usedBy_.load(std::memory_order_acquire) == generation;
    }
    bool InUse() const {
        return usedBy_.load(std::memory_order_acquire) != 0;
    }

    // Media takes its textures back.
    void Withdraw() {
        Use(0);
        ready.store(false, std::memory_order_release);
        kmtReady.store(false, std::memory_order_release);
    }

    void CopyFrom(const EncoderTextures& other) {
        for (int slot = 0; slot < ENCODER_TEXTURE_SLOT_COUNT; ++slot) {
            SetTextureHandle(slot, other.GetTextureHandle(slot));
            SetKmtTextureHandle(slot, other.GetKmtTextureHandle(slot));
        }
        SetFenceHandle(other.GetFenceHandle());
        SetKmtAdapterKey(other.GetKmtAdapterKey());
        SetWidth(other.GetWidth());
        SetHeight(other.GetHeight());
        SetFormat(other.GetFormat());
        ready.store(other.ready.load(std::memory_order_acquire), std::memory_order_release);
        kmtReady.store(other.kmtReady.load(std::memory_order_acquire), std::memory_order_release);
        wantedBy_.store(other.wantedBy_.load(std::memory_order_acquire), std::memory_order_release);
        Use(other.usedBy_.load(std::memory_order_acquire));
    }

    // Atomic accessors for texture handles
    uint64_t GetTextureHandle(int index) const {
        if (index < 0 || index >= ENCODER_TEXTURE_SLOT_COUNT)
            return 0;
        return textureHandles_[index].load(std::memory_order_acquire);
    }
    void SetTextureHandle(int index, uint64_t val) {
        if (index < 0 || index >= ENCODER_TEXTURE_SLOT_COUNT)
            return;
        textureHandles_[index].store(val, std::memory_order_release);
    }

    // KMT handle accessors (global WDDM handles for cross-process Vulkan import)
    uint64_t GetKmtTextureHandle(int index) const {
        if (index < 0 || index >= ENCODER_TEXTURE_SLOT_COUNT)
            return 0;
        return kmtTextureHandles_[index].load(std::memory_order_acquire);
    }
    void SetKmtTextureHandle(int index, uint64_t val) {
        if (index < 0 || index >= ENCODER_TEXTURE_SLOT_COUNT)
            return;
        kmtTextureHandles_[index].store(val, std::memory_order_release);
    }

    uint64_t GetFenceHandle() const {
        return fenceHandle_.load(std::memory_order_acquire);
    }
    void SetFenceHandle(uint64_t val) {
        fenceHandle_.store(val, std::memory_order_release);
    }

    uint64_t GetKmtAdapterKey() const {
        return kmtAdapterKey_.load(std::memory_order_acquire);
    }
    void SetKmtAdapterKey(uint64_t key) {
        kmtAdapterKey_.store(key, std::memory_order_release);
    }

    uint32_t GetWidth() const {
        return width_.load(std::memory_order_acquire);
    }
    void SetWidth(uint32_t val) {
        width_.store(val, std::memory_order_release);
    }

    uint32_t GetHeight() const {
        return height_.load(std::memory_order_acquire);
    }
    void SetHeight(uint32_t val) {
        height_.store(val, std::memory_order_release);
    }

    uint32_t GetFormat() const {
        return format_.load(std::memory_order_acquire);
    }
    void SetFormat(uint32_t val) {
        format_.store(val, std::memory_order_release);
    }

    std::atomic<bool> ready{false};     // True when NT handles are valid
    std::atomic<bool> kmtReady{false};  // True when KMT handles are valid
};

#pragma pack(pop)
