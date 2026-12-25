#include "dx12_hook_internal.h"

DX12DescFreeBackend::~DX12DescFreeBackend()  {
    Shutdown();
}

bool DX12DescFreeBackend::InitDevice(ID3D12Device* dev, DXGI_FORMAT rtvFormat) {
    if (deviceReady_)
        return true;
    device_ = dev;
    if (!CreateRootSignature() || !SetTargetFormat(rtvFormat)) {
        Shutdown();
        return false;
    }
    if (!CreateBuffers()) {
        Shutdown();
        return false;
    }
    deviceReady_ = true;
    return true;
}

bool DX12DescFreeBackend::SetTargetFormat(DXGI_FORMAT rtvFormat) {
    if (!device_ || !rootSig_ || rtvFormat == DXGI_FORMAT_UNKNOWN)
        return false;
    for (int i = 0; i < pipelineCount_; ++i) {
        if (pipelines_[i].format != rtvFormat)
            continue;
        if (activePipelines_ != i) {
            static std::atomic<int> s_retargetLog{0};
            const int logN = s_retargetLog.fetch_add(1, std::memory_order_relaxed);
            if (logN < 32 || (logN % 600) == 0) {
                HookLogImportant("DescFree: render target fmt %d->%d (cached pipelines, formats=%d, switch #%d)",
                                 static_cast<int>(TargetFormat()), static_cast<int>(rtvFormat), pipelineCount_,
                                 logN + 1);
            }
            activePipelines_ = i;
        }
        return true;
    }
    if (pipelineCount_ >= kMaxPipelineFormats) {
        static std::atomic<int> s_fullLog{0};
        if (s_fullLog.fetch_add(1, std::memory_order_relaxed) < 5) {
            HookLogImportant("DescFree: no pipeline slot left for render target fmt %d (formats=%d)",
                             static_cast<int>(rtvFormat), pipelineCount_);
        }
        return false;
    }
    const DXGI_FORMAT previousFormat = TargetFormat();
    FormatPipelines created;
    if (!CreatePipelines(rtvFormat, created))
        return false;
    pipelines_[pipelineCount_] = created;
    activePipelines_ = pipelineCount_++;
    HookLogImportant("DescFree: render target fmt %d->%d (pipelines created, formats=%d)",
                     static_cast<int>(previousFormat), static_cast<int>(rtvFormat), pipelineCount_);
    return true;
}

bool DX12DescFreeBackend::UpdateFontTexture(int fontWidth, int fontHeight, const uint8_t* fontData) {
    if (!device_ || fontWidth <= 0 || fontHeight <= 0 || !fontData)
        return false;

    ID3D12Resource* prevFont = fontBuffer_;
    ID3D12Resource* prevUpload = fontUploadBuffer_;
    const D3D12_GPU_VIRTUAL_ADDRESS prevAddr = fontGpuAddr_;
    const size_t prevSize = fontBufferSize_;
    const bool prevPending = fontUploadPending_;
    const int prevWidth = fontWidth_;
    const int prevHeight = fontHeight_;
    fontBuffer_ = nullptr;
    fontUploadBuffer_ = nullptr;

    if (!Initialize(fontWidth, fontHeight, fontData)) {
        fontBuffer_ = prevFont;
        fontUploadBuffer_ = prevUpload;
        fontGpuAddr_ = prevAddr;
        fontBufferSize_ = prevSize;
        fontUploadPending_ = prevPending;
        fontWidth_ = prevWidth;
        fontHeight_ = prevHeight;
        return false;
    }

    // Frames in flight still sample the old buffer; Render releases it once their slots have finished.
    retiredFonts_.Retire(FontBuffers{prevFont, prevUpload});
    return true;
}

void DX12DescFreeBackend::ReleaseFontBuffers(FontBuffers& buffers) {
    if (buffers.buffer)
        buffers.buffer->Release();
    if (buffers.upload)
        buffers.upload->Release();
    buffers = {};
    HookLogImportant("DescFree: replaced font atlas released");
}

bool DX12DescFreeBackend::Initialize(int fontWidth, int fontHeight, const uint8_t* fontData)  {
    if (!device_ || !fontData)
        return false;
    fontWidth_ = fontWidth;
    fontHeight_ = fontHeight;

    const size_t dataSize = (size_t)fontWidth * fontHeight * 4;  // RGBA8
    fontBufferSize_ = dataSize;

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D12_HEAP_PROPERTIES defaultHeap = {};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = dataSize;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    // D3D12 ignores non-COMMON initial states for buffers.  Start in the
    // real state and record explicit transitions around the one-time copy;
    // relying on implicit COMMON promotion before sampling the same command
    // list was fragile on the x86 NVIDIA path.
    HRESULT hr = device_->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &rd,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&fontBuffer_));
    if (FAILED(hr)) {
        HookLogImportant("DescFree: font default buffer create failed hr=0x%08lX", hr);
        return false;
    }
    fontBuffer_->SetName(L"CE_DescFreeFontDefaultBuffer");

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D12_HEAP_PROPERTIES uploadHeap = {};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    hr = device_->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                          nullptr, IID_PPV_ARGS(&fontUploadBuffer_));
    if (FAILED(hr)) {
        HookLogImportant("DescFree: font upload buffer create failed hr=0x%08lX", hr);
        fontBuffer_->Release();
        fontBuffer_ = nullptr;
        return false;
    }
    fontUploadBuffer_->SetName(L"CE_DescFreeFontUploadBuffer");

    void* mapped = nullptr;
    D3D12_RANGE readRange = {0, 0};
    hr = fontUploadBuffer_->Map(0, &readRange, &mapped);
    if (FAILED(hr)) {
        HookLogImportant("DescFree: font upload buffer map failed hr=0x%08lX", hr);
        fontUploadBuffer_->Release();
        fontUploadBuffer_ = nullptr;
        fontBuffer_->Release();
        fontBuffer_ = nullptr;
        return false;
    }
    memcpy(mapped, fontData, dataSize);
    fontUploadBuffer_->Unmap(0, nullptr);

    fontGpuAddr_ = fontBuffer_->GetGPUVirtualAddress();
    fontUploadPending_ = true;
    HookLogImportant("DescFree: font structured buffer ready (%dx%d, %zu bytes, gpu=0x%llX)", fontWidth, fontHeight,
                     dataSize, (unsigned long long)fontGpuAddr_);
    return true;
}

void DX12DescFreeBackend::SetNextUploadSlot(int allocatorSlot) {
    nextUploadSlot_.store(ce::dx12_overlay_policy::ResolveAllocatorCoupledUploadSlot(allocatorSlot),
                          std::memory_order_release);
}

void DX12DescFreeBackend::Render(const std::vector<CustomOverlay::DrawVertex>& vertices, const std::vector<uint16_t>& indices,
            const std::vector<CustomOverlay::DrawCommand>& commands, int vpW, int vpH)  {
    auto* cmdList = dx12_hook_s_descFreeCmdList;
    if (!cmdList || !deviceReady_ || !fontBuffer_ || vertices.empty() || activePipelines_ < 0)
        return;
    if (fontUploadPending_ && !fontUploadBuffer_)
        return;

    // Rebind the per-slot GPU-completion fence. If the fence object changed
    // (overlay reinit recreates g_State.fence), the recorded guard values
    // belong to a previous fence lifetime — discard them so we never wait on
    // stale guards. The binding pins the fence with an owning reference so a
    // replacement fence can never reuse the old fence's address (ABA reuse
    // would otherwise defeat the pointer comparison and wedge every present
    // for the full liveness timeout; session 20260813_173453).
    if (slotGuardBinding_.RebindIfNeeded(dx12_hook_s_descFreeSlotFence)) {
        for (int i = 0; i < kPoolSize; ++i)
            slotFenceValue_[i] = 0;
    }

    // Bind VB/IB lifetime to the exact allocator whose fence completion was
    // proved before Reset. The old independent four-slot ring could wrap while
    // the 16 allocator slots were still in flight, so changing text geometry
    // exposed mixed old/new glyph vertices even though allocator reuse was safe.
    const int coupledSlot = nextUploadSlot_.exchange(-1, std::memory_order_acq_rel);
    if (coupledSlot < 0) {
        static std::atomic<uint32_t> uncoupledSlotLogs{0};
        const uint32_t count = uncoupledSlotLogs.fetch_add(1, std::memory_order_relaxed);
        if (!ce::dx12_overlay_policy::CanUseFenceGuardedUploadSlotFallback(
                slotGuardBinding_.GetFence() != nullptr, dx12_hook_s_descFreeSlotGuardValue)) {
            if (count < 3 || (count % 600) == 0) {
                HookLogImportant("DescFree: allocator-coupled upload slot missing without a completion guard; "
                                 "draw refused (count=%u)", count + 1);
            }
            return;
        }
        if (count < 3 || (count % 600) == 0) {
            HookLogImportant("DescFree: allocator-coupled upload slot missing; using fence-guarded fallback "
                             "(count=%u)", count + 1);
        }
    }
    const int slot = coupledSlot >= 0 ? coupledSlot : frameIdx_++ % kPoolSize;

    // If a caller published a slot guard, the GPU must have finished the
    // previous frame that used this ring slot before it is overwritten.
    if (!IsUploadSlotReusable(slot)) {
        return;
    }

    size_t vbBytes = vertices.size() * sizeof(CustomOverlay::DrawVertex);
    if (vbBytes > vbSize_[slot]) {
        if (!ResizeBuffer(vb_[slot], vbPtr_[slot], vbSize_[slot], vbBytes))
            return;
        uploadedGeometry_.InvalidateSlot(slot);
    }

    // Upload index data
    size_t ibBytes = indices.size() * sizeof(uint16_t);
    const std::vector<uint16_t>& heldIndices = uploadedGeometry_.IndicesToHold(indices);
    const size_t heldIndexBytes = heldIndices.size() * sizeof(uint16_t);
    if (heldIndexBytes > ibSize_[slot]) {
        if (!ResizeBuffer(ib_[slot], ibPtr_[slot], ibSize_[slot], heldIndexBytes))
            return;
        uploadedGeometry_.InvalidateSlot(slot);
    }

    // Only what this slot's memory does not hold yet (upload_slot_geometry.h).
    const CustomOverlay::UploadSlotGeometry::Plan uploadPlan = uploadedGeometry_.PlanSlot(slot, vertices.size());
    const size_t keptVertexBytes = uploadPlan.firstVertex * sizeof(CustomOverlay::DrawVertex);
    const size_t vertexBytesWritten = uploadPlan.writeVertices ? vbBytes - keptVertexBytes : 0;
    const size_t indexBytesWritten = uploadPlan.writeIndices ? heldIndexBytes : 0;
    if (vertexBytesWritten > 0) {
        memcpy(static_cast<uint8_t*>(vbPtr_[slot]) + keptVertexBytes, vertices.data() + uploadPlan.firstVertex,
               vertexBytesWritten);
    }
    if (indexBytesWritten > 0) {
        memcpy(ibPtr_[slot], heldIndices.data(), indexBytesWritten);
    }
    uploadedGeometry_.MarkWritten(slot);
    CustomOverlay::UploadSlotGeometry::Totals uploadReport;
    if (uploadedGeometry_.NoteBytes(vertexBytesWritten, indexBytesWritten, vbBytes + ibBytes, &uploadReport)) {
        HookLogImportant("[Overlay] DX12 upload over %u frames: vertices=%.1fKB indices=%.1fKB of %.1fKB per frame slots=%u",
                         uploadReport.frames, static_cast<double>(uploadReport.vertexBytes) / 1024.0 / uploadReport.frames,
                         static_cast<double>(uploadReport.indexBytes) / 1024.0 / uploadReport.frames,
                         static_cast<double>(uploadReport.frameBytes) / 1024.0 / uploadReport.frames,
                         uploadReport.slotsUsed);
    }

    // Set pipeline — NO SetDescriptorHeaps!
    cmdList->SetGraphicsRootSignature(rootSig_);

    if (ce::dx12_overlay_policy::ShouldRecordDescFreeFontUpload(fontUploadPending_, fontBuffer_ != nullptr,
                                                                fontUploadBuffer_ != nullptr)) {
        D3D12_RESOURCE_BARRIER fontToCopy = {};
        fontToCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        fontToCopy.Transition.pResource = fontBuffer_;
        fontToCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        fontToCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        fontToCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList->ResourceBarrier(1, &fontToCopy);

        cmdList->CopyBufferRegion(fontBuffer_, 0, fontUploadBuffer_, 0, fontBufferSize_);

        D3D12_RESOURCE_BARRIER fontBarrier = {};
        fontBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        fontBarrier.Transition.pResource = fontBuffer_;
        fontBarrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        fontBarrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        fontBarrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList->ResourceBarrier(1, &fontBarrier);

        fontUploadPending_ = false;
        HookLogImportant("DescFree: font upload recorded to default buffer (%zu bytes, gpu=0x%llX)",
                         fontBufferSize_, (unsigned long long)fontGpuAddr_);
    }

    // Root constants: viewportW, viewportH, hdrMode, paperWhiteNits, fontW, fontH
    float constants[6] = {(float)vpW,     (float)vpH,        (float)hdrMode,
                          paperWhiteNits, (float)fontWidth_, (float)fontHeight_};
    cmdList->SetGraphicsRoot32BitConstants(0, 6, constants, 0);

    // Root SRV: font buffer (StructuredBuffer<uint> at t0)
    cmdList->SetGraphicsRootShaderResourceView(1, fontGpuAddr_);

    // Render target + viewport
    cmdList->OMSetRenderTargets(1, &dx12_hook_s_descFreeRtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0, 0, (float)vpW, (float)vpH, 0, 1};
    D3D12_RECT scissor = {0, 0, (LONG)vpW, (LONG)vpH};
    cmdList->RSSetViewports(1, &vp);
    cmdList->RSSetScissorRects(1, &scissor);

    // Vertex/index buffers
    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    vbv.BufferLocation = vb_[slot]->GetGPUVirtualAddress();
    vbv.SizeInBytes = (UINT)vbBytes;
    vbv.StrideInBytes = sizeof(CustomOverlay::DrawVertex);
    cmdList->IASetVertexBuffers(0, 1, &vbv);

    D3D12_INDEX_BUFFER_VIEW ibv = {};
    ibv.BufferLocation = ib_[slot]->GetGPUVirtualAddress();
    ibv.SizeInBytes = (UINT)ibBytes;
    ibv.Format = DXGI_FORMAT_R16_UINT;
    cmdList->IASetIndexBuffer(&ibv);

    cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // Draw
    ID3D12PipelineState* lastPSO = nullptr;
    const FormatPipelines& targetPipelines = pipelines_[activePipelines_];
    {
        static std::atomic<int> s_commandDetailLog{0};
        const int logFrame = s_commandDetailLog.fetch_add(1, std::memory_order_relaxed);
        if (logFrame < 6) {
            for (size_t cmdIndex = 0; cmdIndex < commands.size(); ++cmdIndex) {
                const auto& cmd = commands[cmdIndex];
                HookLogImportant(
                    "DX12 DIAG: DescFree command frame=%d cmd=%zu textured=%d vtxOff=%u vtxCount=%u idxOff=%u "
                    "idxCount=%u",
                    logFrame, cmdIndex, cmd.useTexture ? 1 : 0, cmd.vertexOffset, cmd.vertexCount, cmd.indexOffset,
                    cmd.indexCount);
            }
        }
    }
    auto drawCommands = [&] {
        for (const auto& cmd : commands) {
            auto* pso = cmd.useTexture ? targetPipelines.textured : targetPipelines.solid;
            if (pso != lastPSO) {
                cmdList->SetPipelineState(pso);
                lastPSO = pso;
            }
            cmdList->DrawIndexedInstanced(cmd.indexCount, 1, cmd.indexOffset, 0, 0);
        }
    };
    drawCommands();
    // The copies that carry the overlay too: same list, geometry, pipelines and viewport, so the upload slot's guard
    // above covers these reads as well - one more render-target bind and the same draws each.
    for (uint32_t i = 0; i < mirrorRtvs_.count; ++i) {
        const D3D12_CPU_DESCRIPTOR_HANDLE mirror{static_cast<SIZE_T>(mirrorRtvs_.targets[i])};
        cmdList->OMSetRenderTargets(1, &mirror, FALSE, nullptr);
        drawCommands();
    }
    slotFenceValue_[slot] = dx12_hook_s_descFreeSlotGuardValue;
    retiredFonts_.NoteDraw(
        static_cast<size_t>(slot),
        [this](size_t other) {
            ID3D12Fence* fence = slotGuardBinding_.GetFence();
            return ce::dx12_overlay_policy::IsOverlayUploadSlotProvedFinished(
                slotFenceValue_[other], fence != nullptr, fence ? fence->GetCompletedValue() : 0);
        },
        ReleaseFontBuffers);

    // DIAGNOSTIC: per-frame overlay GPU footprint (draw count + vertex/index bytes). This is
    // what CE submits to the app's queue each frame; compare 32-bit vs 64-bit hook_debug.log
    // (expected identical — confirming the freeze is WoW64 allocation speed, not a different
    // CE code path — and quantifying how much a cached-texture composite would save).
    {
        static std::atomic<int> s_overlayFootprintLog{0};
        const int n = s_overlayFootprintLog.fetch_add(1, std::memory_order_relaxed);
        if (n < 5 || (n % 600) == 0) {
            HookLogImportant("DX12 DIAG: overlay footprint draws=%zu vbBytes=%zu ibBytes=%zu slot=%d sample=%d",
                             commands.size(), vbBytes, ibBytes, slot, n);
        }
    }
}

void DX12DescFreeBackend::Shutdown()  {
    uploadedGeometry_.InvalidateAll();
    // During process termination, D3D12/NVIDIA driver may be partially torn down.
    // Skip GPU resource cleanup to avoid access violations in driver code.
    if (IsProcessTerminating()) {
        (void)slotGuardBinding_.Detach();
        return;
    }
    for (int i = 0; i < kPoolSize; i++) {
        if (vb_[i]) {
            vb_[i]->Unmap(0, nullptr);
            vb_[i]->Release();
            vb_[i] = nullptr;
        }
        if (ib_[i]) {
            ib_[i]->Unmap(0, nullptr);
            ib_[i]->Release();
            ib_[i] = nullptr;
        }
        vbPtr_[i] = nullptr;
        ibPtr_[i] = nullptr;
        vbSize_[i] = 0;
        ibSize_[i] = 0;
    }
    if (fontBuffer_) {
        fontBuffer_->Release();
        fontBuffer_ = nullptr;
    }
    if (fontUploadBuffer_) {
        fontUploadBuffer_->Release();
        fontUploadBuffer_ = nullptr;
    }
    retiredFonts_.ReleaseAll(ReleaseFontBuffers);
    for (FormatPipelines& pipelines : pipelines_) {
        if (pipelines.textured)
            pipelines.textured->Release();
        if (pipelines.solid)
            pipelines.solid->Release();
        pipelines = FormatPipelines{};
    }
    pipelineCount_ = 0;
    activePipelines_ = -1;
    if (rootSig_) {
        rootSig_->Release();
        rootSig_ = nullptr;
    }
    fontGpuAddr_ = 0;
    fontBufferSize_ = 0;
    fontUploadPending_ = false;
    deviceReady_ = false;
    // Drop the owning slot-fence pin and guards; a fresh InitDevice rebinds
    // via the published static, and the GPU work that referenced this
    // backend's ring is gone.
    slotGuardBinding_.Reset();
    for (int i = 0; i < kPoolSize; ++i)
        slotFenceValue_[i] = 0;
    nextUploadSlot_.store(-1, std::memory_order_release);
}

bool DX12DescFreeBackend::CreateRootSignature() {
    // Parameter 0: 6 root constants at b0
    //   [0-1] viewportSize, [2] hdrMode, [3] paperWhiteNits, [4-5] fontTexSize
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = 6;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    // Parameter 1: root SRV at t0 (font StructuredBuffer<uint>)
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 2;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;  // No sampler needed — manual bilinear in shader
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        HookLogImportant("DescFree: SerializeRootSignature failed hr=0x%08lX", hr);
        if (err)
            err->Release();
        return false;
    }
    hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig_));
    blob->Release();
    if (err)
        err->Release();
    if (FAILED(hr)) {
        HookLogImportant("DescFree: CreateRootSignature failed hr=0x%08lX", hr);
        return false;
    }
    return true;
}

bool DX12DescFreeBackend::CreatePipelines(DXGI_FORMAT rtvFormat, FormatPipelines& out) {
    D3D12_INPUT_ELEMENT_DESC inputLayout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = {inputLayout, 3};
    psoDesc.pRootSignature = rootSig_;
    psoDesc.VS = {g_VS_5_0, sizeof(g_VS_5_0)};
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;

    // Alpha blending
    D3D12_RENDER_TARGET_BLEND_DESC& blendRT = psoDesc.BlendState.RenderTarget[0];
    blendRT.BlendEnable = TRUE;
    blendRT.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    blendRT.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOp = D3D12_BLEND_OP_ADD;
    blendRT.SrcBlendAlpha = D3D12_BLEND_ONE;
    blendRT.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blendRT.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blendRT.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    psoDesc.DepthStencilState.DepthEnable = FALSE;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = rtvFormat;
    psoDesc.SampleDesc.Count = 1;

    FormatPipelines created;
    created.format = rtvFormat;

    // Textured PSO — uses StructuredBuffer<uint> (descriptor-free)
    psoDesc.PS = {g_PS_Textured_DescFree_5_0, sizeof(g_PS_Textured_DescFree_5_0)};
    HRESULT hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&created.textured));
    if (FAILED(hr)) {
        HookLogImportant("DescFree: CreatePSO(textured) fmt=%d failed hr=0x%08lX", static_cast<int>(rtvFormat), hr);
        return false;
    }

    // Solid PSO — no texture, uses same root sig (t0 unused)
    psoDesc.PS = {g_PS_Solid_5_0, sizeof(g_PS_Solid_5_0)};
    hr = device_->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&created.solid));
    if (FAILED(hr)) {
        HookLogImportant("DescFree: CreatePSO(solid) fmt=%d failed hr=0x%08lX", static_cast<int>(rtvFormat), hr);
        created.textured->Release();
        return false;
    }

    HookLogImportant("DescFree: PSOs created (fmt=%d)", static_cast<int>(rtvFormat));
    out = created;
    return true;
}

bool DX12DescFreeBackend::CreateBuffers() {
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12_RANGE readRange = {0, 0};
    for (int i = 0; i < kPoolSize; i++) {
        rd.Width = kInitVBBytes;
        HRESULT hr = device_->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vb_[i]));
        if (FAILED(hr))
            return false;
        vb_[i]->Map(0, &readRange, &vbPtr_[i]);
        vbSize_[i] = kInitVBBytes;

        rd.Width = kInitIBBytes;
        hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&ib_[i]));
        if (FAILED(hr))
            return false;
        ib_[i]->Map(0, &readRange, &ibPtr_[i]);
        ibSize_[i] = kInitIBBytes;
    }
    return true;
}

bool DX12DescFreeBackend::ResizeBuffer(ID3D12Resource*& buf, void*& ptr, size_t& curSize, size_t needed) {
    size_t newSize = curSize;
    while (newSize < needed)
        newSize *= 2;

    buf->Unmap(0, nullptr);
    buf->Release();

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = newSize;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&buf));
    if (FAILED(hr))
        return false;

    D3D12_RANGE readRange = {0, 0};
    buf->Map(0, &readRange, &ptr);
    curSize = newSize;
    return true;
}

bool DX12DescFreeBackend::IsUploadSlotReusable(int slot) {
    ID3D12Fence* slotFence = slotGuardBinding_.GetFence();
    if (!slotFence || slot < 0 || slot >= kPoolSize) {
        return true;
    }
    const UINT64 guardValue = slotFenceValue_[slot];
    const UINT64 completedValue = slotFence->GetCompletedValue();
    if (!ce::dx12_overlay_policy::IsOverlayUploadSlotInFlight(guardValue, completedValue)) {
        if (inFlightSkipStreak_ != 0) {
            HookLogImportant("DescFree: upload ring retiring again after %u in-flight draw skip(s) (slot=%d "
                             "guard=%llu completed=%llu)",
                             inFlightSkipStreak_, slot, (unsigned long long)guardValue,
                             (unsigned long long)completedValue);
            inFlightSkipStreak_ = 0;
        }
        return true;
    }
    // Never block the present thread here (see IsOverlayUploadSlotInFlight):
    // the queue that owes this completion may belong to an FG runtime that is
    // not retiring CE's work. Skipping the draw keeps the in-flight GPU reads
    // intact exactly as a wait would.
    ++inFlightSkipStreak_;
    static std::atomic<int> s_slotInFlightLog{0};
    const int logN = s_slotInFlightLog.fetch_add(1, std::memory_order_relaxed);
    if (logN < 40 || (logN % 600) == 0) {
        HookLogImportant(
            "DescFree: slot %d still in flight (guard=%llu completed=%llu streak=%u) — no GPU-completion wait on "
            "the present thread; overlay draw skipped this frame",
            slot, (unsigned long long)guardValue, (unsigned long long)completedValue, inFlightSkipStreak_);
    }
    return false;
}

void DX12OverlayState::Cleanup() {
    std::lock_guard<std::recursive_mutex> resources(dx12_hook_g_OverlayMutex);
    RetireOverlayGpuResources(true, true);
    ReleaseDX12SharpenResources();
    backBuffers.clear();
    offscreenWidth = 0;
    offscreenHeight = 0;
    offscreenFormat = DXGI_FORMAT_UNKNOWN;
    overlayInit = false;
    syncInit = false;
    crossQueueFenceValue = 0;
    cachedSC3 = nullptr;  // weak ref, no Release needed
}

DX12Context::DX12Context(ID3D12Device* d, ID3D12CommandQueue* q) : device(d), queue(q) {
    if (device)
        device->AddRef();
    if (queue)
        queue->AddRef();
}

DX12Context::~DX12Context() {
    if (device) {
        device->Release();
        device = nullptr;
    }
    if (queue) {
        queue->Release();
        queue = nullptr;
    }
}

DX12Context::DX12Context(DX12Context&& other) noexcept : device(other.device), queue(other.queue) {
    other.device = nullptr;
    other.queue = nullptr;
}

bool DX12Context::IsValid() const {
    return device != nullptr && queue != nullptr;
}

ScopedForwardedCreateSwapchainForHwndCallerContext::ScopedForwardedCreateSwapchainForHwndCallerContext(const void* callerAddress, const char* callerModulePath)
    : previousContext_(dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext) {
    dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext = {};
    dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerAddress = callerAddress;
    if (callerModulePath && *callerModulePath) {
        strncpy_s(dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath,
                  sizeof(dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext.callerModulePath), callerModulePath,
                  _TRUNCATE);
    }
}

ScopedForwardedCreateSwapchainForHwndCallerContext::~ScopedForwardedCreateSwapchainForHwndCallerContext() {
    dx12_hook_s_forwardedCreateSwapchainForHwndCallerContext = previousContext_;
}

ScopedForwardedCreateSwapchainForHwndInlineSideEffectGuard::ScopedForwardedCreateSwapchainForHwndInlineSideEffectGuard()
    : previousDepth_(dx12_hook_s_forwardedCreateSwapchainForHwndInlineDepth),
      previousHandled_(dx12_hook_s_forwardedCreateSwapchainForHwndInlineHandled) {
    dx12_hook_s_forwardedCreateSwapchainForHwndInlineDepth = previousDepth_ + 1;
    dx12_hook_s_forwardedCreateSwapchainForHwndInlineHandled = false;
}

ScopedForwardedCreateSwapchainForHwndInlineSideEffectGuard::~ScopedForwardedCreateSwapchainForHwndInlineSideEffectGuard() {
    dx12_hook_s_forwardedCreateSwapchainForHwndInlineDepth = previousDepth_;
    dx12_hook_s_forwardedCreateSwapchainForHwndInlineHandled = previousHandled_;
}

bool ScopedForwardedCreateSwapchainForHwndInlineSideEffectGuard::InlineHandledForwardedCall() const {
    return dx12_hook_s_forwardedCreateSwapchainForHwndInlineHandled;
}

 ScopedCEOverlayECLSubmission::ScopedCEOverlayECLSubmission(const char* reason)
    : previousReason_(dx12_hook_s_insideCEOverlayECLReason), submitProbe_(reason) {
    ++dx12_hook_s_insideCEOverlayECLDepth;
    dx12_hook_s_insideCEOverlayECLReason = reason;
}

ScopedCEOverlayECLSubmission::~ScopedCEOverlayECLSubmission() {
    dx12_hook_s_insideCEOverlayECLReason = previousReason_;
    --dx12_hook_s_insideCEOverlayECLDepth;
}
