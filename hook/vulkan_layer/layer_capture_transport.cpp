#include "layer_capture_internal.h"

#include "common/capture/frame_ring_publication.h"
#include "common/capture/producer_turn.h"
#include "common/logging/log_meter.h"
#include "hook/present/presented_color_report.h"

// What the capture states hand to media: the textures their frames are copied into, and each frame. A process can present
// with several devices, each with textures, size and fence of its own, so everything here goes by the capture state it is
// asked for and nothing by the process.

namespace {

// Under layer_capture_g_CaptureMutex.
std::unordered_map<VkDevice, uint32_t> g_deviceNumbers;

FrameGeometry GeometryOf(const VulkanCaptureState& state) {
    return {state.captureWidth, state.captureHeight, DxgiFormat(static_cast<VkFormat>(state.captureFormat)),
            static_cast<int32_t>(static_cast<uint32_t>(state.luidKey)), static_cast<int32_t>(state.luidKey >> 32)};
}

void LogUnpublishedFrame(const ce::frame_ring::Publication& result, uint32_t generation, uint32_t sourcePid) {
    static std::atomic<uint32_t> s_count{0};
    const uint32_t count = s_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 4 || count % 1000u == 0u) {
        LayerLog("Vulkan Layer: Capture frame not published: %s (w=%u depth=%u transport=%u profileSourcePid=%u count=%u)",
                 ce::frame_ring::OutcomeName(result.outcome), result.index, result.depth, generation, sourcePid, count);
    }
}

}  // namespace

uint64_t EncoderTexturesProducer(VkDevice device) {
    static uint32_t s_lastNumber = 0;
    uint32_t& number = g_deviceNumbers[device];
    if (number == 0)
        number = ++s_lastNumber;
    return EncoderTextures::Producer(GetCurrentProcessId(), number);
}

bool PublishCaptureTransport(SwapchainData& sd, VulkanCaptureState& state, const HANDLE* textures, uint32_t count,
                             HANDLE fence, bool mediasOwn) {
    state.transportGeneration = 0;
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem)
        return false;
    ce::producer::Transport transport;
    for (uint32_t i = 0; i < count && i < transport.textures.size(); i++)
        transport.textures[i] = reinterpret_cast<uint64_t>(textures[i]);
    transport.fence = reinterpret_cast<uint64_t>(fence);
    transport.geometry = GeometryOf(state);
    transport.encoderTextures = mediasOwn;
    if (state.interopMode == VulkanCaptureInteropMode::kDxvkD3D11 && !state.encoderImport.GivenUp())
        transport.wantsEncoderTextures = EncoderTexturesProducer(state.device);
    ce::producer::Refusal refusal{};
    // The layer makes its textures with the swapchain, long before anybody records.
    const uint32_t generation = ce::producer::PublishTransport(*mem, GetCurrentProcessId(), transport, &refusal,
                                                               ce::producer::VacantPlace::kLeave);
    if (generation == 0) {
        sd.transport.Refused();
        LayerLog("Vulkan Layer: Shared transport not published: %s (swapchain=0x%llx session source PID %u)",
                 refusal == ce::producer::Refusal::kOtherWriter ? "another capture is writing"
                                                                : "the session follows another game",
                 LayerLogHandle(state.swapchain), mem->GetSourcePid());
        return false;
    }
    state.transportGeneration = generation;
    sd.transport.Published(generation);
    LayerLog("Vulkan Layer: Published shared transport generation %u: swapchain=0x%llx device=%p %u textures %ux%u "
             "format=%u first=%p fence=%p mediasOwn=%d",
             generation, LayerLogHandle(state.swapchain), state.device, count, transport.geometry.width,
             transport.geometry.height, transport.geometry.format, count ? textures[0] : nullptr, fence,
             mediasOwn ? 1 : 0);
    return true;
}

void PublishCaptureFrame(const VulkanCaptureState& state, int32_t textureIndex, uint64_t fenceValue,
                         int64_t timestampQpc, const FrameCaptureMetadata* metadata) {
    auto* mem = g_IPCClient.GetSharedMem();
    if (!mem || state.transportGeneration == 0)
        return;
    ce::frame_ring::Frame frame;
    frame.timestampQpc = timestampQpc;
    frame.fenceValue = fenceValue;
    frame.textureIndex = textureIndex;
    frame.transportGeneration = state.transportGeneration;
    frame.geometry = GeometryOf(state);
    const SwapchainData* shown = VulkanLayerState::Get().GetSwapchainData(state.swapchain);
    const PresentedColor color = ce::presentation_color::ReportedColor(ce::presentation_color::ResolveVulkan(
        static_cast<VkFormat>(state.captureFormat), state.colorSpace));
    const uint64_t pixels = static_cast<uint64_t>(state.captureWidth) * state.captureHeight;
    frame.color = ce::presentation_color::StampFrameColor(*mem, color, PresentedColorObserver::kVulkan,
                                                          shown ? shown->window : nullptr, pixels);
    frame.metadata = metadata;
    const ce::frame_ring::Publication published = ce::frame_ring::Publish(*mem, GetCurrentProcessId(), frame);
    if (!published) {
        LogUnpublishedFrame(published, state.transportGeneration, mem->GetSourcePid());
        return;
    }
    if (published.index < 3 || published.index % 10000u == 0u) {
        LayerLog("Vulkan Layer: Published capture frame (w=%u depth=%u texture=%d fence=%llu transport=%u)",
                 published.index, published.depth, textureIndex, static_cast<unsigned long long>(fenceValue),
                 state.transportGeneration);
    }
    if (published.wasEmpty)
        g_IPCClient.SignalInjectFrameReady();
}

void WithdrawCaptureTransports(VkDevice device, const std::vector<uint32_t>& generations) {
    const auto number = g_deviceNumbers.find(device);
    auto* mem = g_IPCClient.GetSharedMem();
    if (mem) {
        if (number != g_deviceNumbers.end())
            mem->encoderTextures.GiveUp(EncoderTexturesProducer(device));
        for (const uint32_t generation : generations) {
            if (mem->encoderTextures.EndUse(generation)) {
                // Media frees the textures it kept for this device.
                mem->encoderTextures.kmtReady.store(false, std::memory_order_release);
                LayerLog("Vulkan Layer: Ended the use of media's textures on vkDestroyDevice (transport=%u)", generation);
            }
        }
    }
    if (number != g_deviceNumbers.end())
        g_deviceNumbers.erase(number);
}
