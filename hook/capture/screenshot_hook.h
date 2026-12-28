#pragma once

#include <stdint.h>

#include <memory>
#include <vector>

#include "common/ipc/shared_defs.h"
#include "hook/present/presentation_color.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12Resource;
struct IUnknown;
struct ScreenshotTask;

uint64_t GetPendingScreenshotRequestId(SharedMemoryLayout* sharedMemory);

// This capture path cannot answer the request. Does nothing when another path has claimed it, or when the functions below
// have: they complete a request they claimed themselves, also when they return false.
void CompleteScreenshotRequest(SharedMemoryLayout* sharedMemory, uint64_t requestId, ScreenshotRequestStatus status,
                               uint32_t error);

// `headerFlags` are ScreenshotRawHeaderV2::kFlag* (a colour space the hook could not see, for one).
bool QueueScreenshotPixels(SharedMemoryLayout* sharedMemory, uint64_t requestId, const uint8_t* pixels, uint32_t width,
                           uint32_t height, uint32_t rowPitch, ScreenshotPixelFormat pixelFormat,
                           ScreenshotColorEncoding colorEncoding, uint32_t headerFlags = 0);

bool QueueOwnedScreenshotPixels(SharedMemoryLayout* sharedMemory, uint64_t requestId, std::vector<uint8_t>&& pixels,
                                uint32_t width, uint32_t height, uint32_t rowPitch,
                                ScreenshotPixelFormat pixelFormat, ScreenshotColorEncoding colorEncoding,
                                uint32_t headerFlags = 0);

// The header flags a presentation contract implies.
uint32_t ScreenshotHeaderFlagsFor(const ce::presentation_color::PresentationContract& contract);

bool SaveD3D11TextureAsScreenshotRaw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                                     SharedMemoryLayout* sharedMemory, uint64_t requestId,
                                     ce::presentation_color::PresentationContract presentation);

// The readback of a D3D12 texture for one screenshot request, in two steps. Prepare() does everything that can be
// refused while nothing is on the GPU: it claims the worker slot and the request - which is no longer pending from
// then on, so no other route serves it as well - and records the copy. Submit() queues it and hands it to the worker.
// A producer that fills `source` with GPU work of its own prepares before it submits that work: refused afterwards,
// the objects the GPU still uses would have no owner that outlives it (Talos with DLSS frame generation,
// 20261211_092313: device hung).
class PreparedDx12Screenshot {
public:
    PreparedDx12Screenshot();
    // Prepared and never submitted: the slot is returned and the request completed as failed.
    ~PreparedDx12Screenshot();
    PreparedDx12Screenshot(const PreparedDx12Screenshot&) = delete;
    PreparedDx12Screenshot& operator=(const PreparedDx12Screenshot&) = delete;

    // `source` is read from and returned to COMMON. `keepAlive` (up to ScreenshotDx12Readback::kMaxRetained objects)
    // stays referenced until the GPU finished the copy: what `source` and the work filling it need.
    bool Prepare(ID3D12Device* device, ID3D12Resource* source, SharedMemoryLayout* sharedMemory, uint64_t requestId,
                 ce::presentation_color::PresentationContract presentation, IUnknown* const* keepAlive = nullptr,
                 size_t keepAliveCount = 0);
    bool Submit(ID3D12CommandQueue* queue);

private:
    std::unique_ptr<ScreenshotTask> task_;
};

// Both steps at once, for a source that is already complete on `queue`.
bool SaveDX12TextureAsScreenshotRaw(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* backBuffer,
                                    SharedMemoryLayout* sharedMemory, uint64_t requestId,
                                    ce::presentation_color::PresentationContract presentation);

void ShutdownScreenshotWorker();
