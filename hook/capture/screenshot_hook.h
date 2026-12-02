#pragma once

#include <stdint.h>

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

uint64_t GetPendingScreenshotRequestId(SharedMemoryLayout* sharedMemory);

void CompleteScreenshotRequest(SharedMemoryLayout* sharedMemory, uint64_t requestId, ScreenshotRequestStatus status,
                               uint32_t error, ScreenshotPayloadKind payloadKind = ScreenshotPayloadKind::None);

bool QueueScreenshotPixels(SharedMemoryLayout* sharedMemory, uint64_t requestId, const uint8_t* pixels, uint32_t width,
                           uint32_t height, uint32_t rowPitch, ScreenshotPixelFormat pixelFormat,
                           ScreenshotColorEncoding colorEncoding);

bool QueueOwnedScreenshotPixels(SharedMemoryLayout* sharedMemory, uint64_t requestId, std::vector<uint8_t>&& pixels,
                                uint32_t width, uint32_t height, uint32_t rowPitch,
                                ScreenshotPixelFormat pixelFormat, ScreenshotColorEncoding colorEncoding);

bool SaveD3D11TextureAsScreenshotRaw(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                                     SharedMemoryLayout* sharedMemory, uint64_t requestId,
                                     ce::presentation_color::Encoding presentationEncoding);

// `keepAlive` (up to ScreenshotDx12Readback::kMaxRetained objects) stays referenced until the readback completed:
// what the copy reads that the caller releases right after this call.
bool SaveDX12TextureAsScreenshotRaw(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Resource* backBuffer,
                                    SharedMemoryLayout* sharedMemory, uint64_t requestId,
                                    ce::presentation_color::Encoding presentationEncoding,
                                    IUnknown* const* keepAlive = nullptr, size_t keepAliveCount = 0);

void ShutdownScreenshotWorker();
