#pragma once

// What is in the source frames that carry the timestamp of the frame before.
//
// Windows hands out such pairs several times a second while a game runs (14,000 in one recording of 35 minutes). A CFR
// recording keeps both, because the second one is a picture of its own (948 of 953 in the recording that settled it).
// Nothing in the timestamps says whether that also holds for the next game or Windows version, so this looks: a few
// thin rows of each frame are copied to a readback buffer and the pair is compared byte by byte.
// It also counts how often a pair sits next to a hole in the source, that is, whether the second picture belongs to
// a refresh that has no frame of its own.
//
// Costs: plain copies on the capture context, for one second out of kSampleEverySeconds, and reads that never wait.
// No pipeline state is touched, so the context needs no lock beyond the device's own multithread protection.

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <wrl/client.h>

namespace ce::wgc {

class SameStampFrames {
public:
    static constexpr uint32_t kRows = 16;
    static constexpr int64_t kSampleEverySeconds = 8;

    struct Stats {
        uint64_t frames = 0;         // source frames with a stamp of their own
        uint64_t pairs = 0;          // frames with the stamp of the frame before
        uint64_t compared = 0;       // of those, looked at
        uint64_t newPicture = 0;     // of those, showing something else than the frame before
        uint64_t shownNext = 0;      // new pictures that the following frame shows as well, so nothing was lost
        uint64_t holesBefore = 0;    // pairs right after a hole in the source
        uint64_t holesAfter = 0;     // pairs right before one
        uint64_t holes = 0;          // all holes: more than 1.5 of the usual time between two frames
    };

    // Capture must never wait for the GPU. Tests do, so that their counts do not depend on how fast it is.
    explicit SameStampFrames(bool waitForReads = false)
        : mapFlags_(waitForReads ? 0u : static_cast<UINT>(D3D11_MAP_FLAG_DO_NOT_WAIT)) {}

    // Every source frame in the order it arrived, recorded or not. The texture only has to stay valid for the call;
    // without one the frame is counted but not compared. Calls must not overlap.
    void Observe(int64_t stampQpc, int64_t qpcFrequency, ID3D11Device* device, ID3D11DeviceContext* context,
                 ID3D11Texture2D* texture);

    // Forgets everything and releases the readback buffers.
    void Reset();

    const Stats& Counts() const { return stats_; }
    // The summary for the log; empty when no pair was seen.
    std::string Describe() const;

private:
    static constexpr size_t kSlots = 8;
    static constexpr size_t kNone = kSlots;

    struct Slot {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> rows;
        uint32_t users = 0;  // comparisons still waiting for this copy
    };
    struct Comparison {
        size_t first = kNone;
        size_t second = kNone;
        // For the frame after a pair: whether the pair's second picture was new, known once that one was read.
        bool following = false;
    };

    bool IsHole(int64_t gap) const;
    void CountArrival(bool pair, int64_t stampQpc);
    size_t CopyRows(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture);
    void ReadFinished(ID3D11DeviceContext* context);
    void DropReadback();

    UINT mapFlags_;
    Stats stats_;
    int64_t firstStamp_ = 0;
    int64_t lastStamp_ = 0;
    int64_t lastGap_ = 0;
    int64_t usualGap_ = 0;
    bool lastWasPair_ = false;

    std::array<Slot, kSlots> slots_;
    std::vector<Comparison> waiting_;
    size_t lastSlot_ = kNone;
    bool lastPairCompared_ = false;
    bool lastPairWasNew_ = false;
    ID3D11Device* device_ = nullptr;  // not owned, only compared
    UINT width_ = 0;
    UINT height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
};

}  // namespace ce::wgc
