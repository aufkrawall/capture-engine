#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "source_fragment_reader.h"

namespace {

std::string ReadSource(const std::filesystem::path& relativePath) {
    return ce::test_source::ReadLogicalSource(std::filesystem::current_path() / relativePath);
}

std::string FunctionBody(const std::string& source, const std::string& signature,
                         const std::string& nextSignature) {
    const size_t begin = source.find(signature);
    if (begin == std::string::npos)
        return {};
    const size_t end = source.find(nextSignature, begin + signature.size());
    return source.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

}  // namespace

TEST(FinalOutputCaptureSourceTest, VulkanCaptureNeverWaitsAndCarriesFinalOutputTiming) {
    const std::string captureSource = ReadSource("hook/vulkan_layer/layer_capture.cpp");
    const std::string transportSource = ReadSource("hook/vulkan_layer/layer_capture_transport.cpp");
    ASSERT_FALSE(captureSource.empty());
    ASSERT_FALSE(transportSource.empty());

    const std::string captureBody =
        FunctionBody(captureSource, "bool CaptureFrame(", "// ---- Vulkan Screenshot ----");
    ASSERT_FALSE(captureBody.empty());
    EXPECT_NE(captureBody.find("std::try_to_lock"), std::string::npos);
    EXPECT_NE(captureBody.find("injectProducerCaptureLockDrops"), std::string::npos);
    EXPECT_NE(captureBody.find("metadata->timestampQpc"), std::string::npos);
    EXPECT_NE(captureBody.find("PublishCaptureFrame(state, static_cast<int32_t>(slotIndex), encoderFenceValue,"),
              std::string::npos);

    const std::string publishBody =
        FunctionBody(transportSource, "void PublishCaptureFrame(", "void WithdrawCaptureTransports(");
    ASSERT_FALSE(publishBody.empty());
    EXPECT_NE(publishBody.find("frame.metadata = metadata;"), std::string::npos);
    EXPECT_NE(publishBody.find("ce::frame_ring::Publish("), std::string::npos);
}

TEST(FinalOutputCaptureSourceTest, VulkanGeneratedPresentsUseVirtualAndScheduledDisplayTiming) {
    const std::string present = ReadSource("hook/vulkan_layer/vulkan_layer_present.cpp");
    const std::string timing = ReadSource("hook/vulkan_layer/vulkan_final_output_capture.cpp");
    ASSERT_FALSE(present.empty());
    ASSERT_FALSE(timing.empty());

    const std::string captureBody =
        FunctionBody(present, "auto doCapture = [&]()", "auto doScreenshot = [&]()");
    ASSERT_FALSE(captureBody.empty());
    EXPECT_NE(captureBody.find("finalGeneratedOutput"), std::string::npos);
    EXPECT_NE(present.find("finalOutputMeteredPresentsRemaining"), std::string::npos)
        << "VkSetPresentConfigNV applies to the whole following Present batch";
    const size_t plan = captureBody.find("PlanVulkanFinalOutputCapture");
    const size_t throttle = captureBody.find("throttleCapture.load");
    ASSERT_NE(plan, std::string::npos);
    ASSERT_NE(throttle, std::string::npos);
    EXPECT_LT(plan, throttle) << "throttled outputs still consume their virtual ordinal";
    EXPECT_NE(captureBody.find("&captureDone"), std::string::npos);
    EXPECT_NE(captureBody.find("captureMetadata"), std::string::npos);

    EXPECT_NE(timing.find("NextFinalOutputTimestampQpc"), std::string::npos);
    EXPECT_NE(timing.find("CaptureDisplayTimingPublicationWatermark"), std::string::npos);
    EXPECT_NE(timing.find("ObserveFinalOutputSourcePresent"), std::string::npos);
    EXPECT_NE(timing.find("kFinalOutputCfrPublicationHeadroomPermille"), std::string::npos);
    EXPECT_NE(timing.find("std::try_to_lock"), std::string::npos);
    EXPECT_NE(timing.find("UpdateFinalOutputCaptureEpoch"), std::string::npos);
    EXPECT_NE(present.find("UpdateFinalOutputCaptureEpoch"), std::string::npos)
        << "an inactive recording must retire the prior Vulkan capture epoch even when doCapture is not called";
    const size_t routePublication = present.find("SetInjectFinalOutputCaptureAvailable");
    const size_t limiterApply = present.find("g_SharedFpsLimiter.Apply");
    ASSERT_NE(routePublication, std::string::npos);
    ASSERT_NE(limiterApply, std::string::npos);
    EXPECT_LT(routePublication, limiterApply)
        << "limiter source semantics must be known before pacing and the media inject handshake";

    const std::string correlator =
        ReadSource("captureengine/media/media_main_encoder_inject_display_timing.cpp");
    const std::string engineSource =
        ReadSource("common/capture/capture_policy/final_output_display_timing_engine.h");
    ASSERT_FALSE(correlator.empty());
    ASSERT_FALSE(engineSource.empty());
    EXPECT_NE(correlator.find("injectDisplayTimingEngine.Refresh("), std::string::npos)
        << "media session must delegate final-output timing to FinalOutputDisplayTimingEngine";
    EXPECT_NE(engineSource.find("queuedFrame.frameIndex == observation.frameIndex"),
              std::string::npos)
        << "delayed display evidence must not retime a reused ring slot";
    EXPECT_NE(engineSource.find("NormalizeFinalOutputDisplayTimestampQpc"),
              std::string::npos)
        << "display cadence must be retained without adding absolute driver queue latency";
    EXPECT_NE(engineSource.find("matchedScreenTime ? NormalizeFinalOutputDisplayTimestampQpc"),
              std::string::npos)
        << "a flip-latch timestamp is not a cadence; its residual must not reach the recording timeline";

    const std::string encoderLoopStart =
        ReadSource("captureengine/media/media_main_encoder_01_loop_start.cpp");
    ASSERT_FALSE(encoderLoopStart.empty());
    EXPECT_NE(encoderLoopStart.find("ShouldThrottleInjectProducer"), std::string::npos);
    EXPECT_EQ(encoderLoopStart.find("queueDepth >= queuePressureThreshold"),
              std::string::npos)
        << "intentional retained history must not feed producer throttling";
}

TEST(FinalOutputCaptureSourceTest, VulkanGeneratedOutputIsPlannedOnceWhoeverCapturesIt) {
    const std::string present = ReadSource("hook/vulkan_layer/vulkan_layer_present.cpp");
    const std::string submit = ReadSource("hook/vulkan_layer/vulkan_pre_third_party_capture_submit.cpp");
    ASSERT_FALSE(present.empty());
    ASSERT_FALSE(submit.empty());

    // The overlay's submit runs BEFORE the present that owns a generated output, so
    // the pre-third-party capture plans it - and the present must then leave that
    // output's virtual ordinal alone instead of advancing the same clock twice.
    EXPECT_NE(submit.find("PlanVulkanFinalOutputCapture"), std::string::npos)
        << "the pre-overlay capture carries the generated output's metadata itself";
    EXPECT_NE(submit.find("preOverlayFinalOutputPlanned.store"), std::string::npos);
    const std::string captureBody =
        FunctionBody(present, "auto doCapture = [&]()", "auto doScreenshot = [&]()");
    ASSERT_FALSE(captureBody.empty());
    EXPECT_NE(captureBody.find("preOverlayFinalOutputPlanned"), std::string::npos)
        << "the present must not consume an ordinal the submit site already spent";
    const size_t ownership = captureBody.find("const bool ownsFinalOutputPlan");
    const size_t plan = captureBody.find("PlanVulkanFinalOutputCapture");
    ASSERT_NE(ownership, std::string::npos);
    ASSERT_NE(plan, std::string::npos);
    EXPECT_LT(ownership, plan) << "ownership is decided before anything is planned";
}

TEST(FinalOutputCaptureSourceTest, VulkanIneligiblePresentStillEndsTheAcquire) {
    const std::string present = ReadSource("hook/vulkan_layer/vulkan_layer_present.cpp");
    ASSERT_FALSE(present.empty());

    // Alt-tabbing drops capture eligibility while the application keeps acquiring
    // and presenting. Popping the acquire FIFO only on the capturing path leaves
    // those acquisitions in place, and the first overlay submit after the resume
    // resolves one that was presented minutes ago.
    const size_t notWhitelisted = present.find("if (!g_LayerState.whitelisted.load");
    ASSERT_NE(notWhitelisted, std::string::npos);
    const size_t forwarded = present.find("disp->fp_vkQueuePresentKHR(queue, pPresentInfo)", notWhitelisted);
    ASSERT_NE(forwarded, std::string::npos);
    const size_t noted = present.find("NotePresentedWithoutCapture", notWhitelisted);
    ASSERT_NE(noted, std::string::npos) << "the ineligible present path still has to reset the acquire FIFO";
    EXPECT_LT(noted, forwarded) << "the reset applies to this present, before it is forwarded";
}

TEST(FinalOutputCaptureSourceTest, VulkanCommandBufferResolvesWithoutItsLoaderKey) {
    const std::string state = ReadSource("hook/vulkan_layer/vulkan_layer_state.cpp");
    ASSERT_FALSE(state.empty());

    // A layer above CE that wraps VkCommandBuffer, or an ICD that stamps its own
    // dispatch table, leaves the loader key with nothing - and returning null there
    // drops a vkCmdBeginRenderPass the application made correctly.
    const size_t resolution = state.find("DeviceDispatch* VulkanLayerState::GetDispatchForCommandBuffer");
    ASSERT_NE(resolution, std::string::npos);
    const size_t next = state.find("void VulkanLayerState::RegisterCommandBufferOwner", resolution);
    ASSERT_NE(next, std::string::npos);
    const std::string body = state.substr(resolution, next - resolution);
    EXPECT_NE(body.find("m_CommandBufferOwners"), std::string::npos)
        << "the device CE recorded for this buffer answers exactly, on any number of devices";
    EXPECT_NE(body.find("m_Devices.size() == 1"), std::string::npos)
        << "and the sole registered device is the last resort, exactly like GetInstanceDispatch";
}

TEST(FinalOutputCaptureSourceTest, DX12RecordingStartsWithFreshFinalOutputClock) {
    const std::string timing = ReadSource("hook/d3d12/dx12_hook_final_output_capture.cpp");
    ASSERT_FALSE(timing.empty());

    const std::string plan = FunctionBody(
        timing, "DX12FinalOutputCapturePlan DX12_PlanStreamlineFinalOutputCapture(",
        "bool DX12_TryClaimStreamlineFinalOutputCapture(");
    ASSERT_FALSE(plan.empty());
    const size_t captureCandidate = plan.find("plan.captureCandidate =");
    const size_t epochReset = plan.find("UpdateFinalOutputCaptureEpoch");
    const size_t timestamp = plan.find("NextFinalOutputTimestampQpc");
    ASSERT_NE(captureCandidate, std::string::npos);
    ASSERT_NE(epochReset, std::string::npos);
    ASSERT_NE(timestamp, std::string::npos);
    const size_t routePublication = plan.find("DX12_ShouldUseStreamlineFinalOutputCapture");
    ASSERT_NE(routePublication, std::string::npos);
    EXPECT_LT(routePublication, captureCandidate)
        << "source-domain publication must precede the delayed media handshake";
    EXPECT_LT(captureCandidate, epochReset);
    EXPECT_LT(epochReset, timestamp);
    EXPECT_NE(timing.find("SetInjectFinalOutputCaptureAvailable"), std::string::npos)
        << "the final-output route must publish its limiter domain before recording starts";
}

TEST(FinalOutputCaptureSourceTest, VideoRecordingStartsDisplayTimingWithoutSensorOverlayRows) {
    const std::string engine = ReadSource("runtime/core/engine.cpp");
    const std::string policy = ReadSource("runtime/core/service_policy.h");
    const std::string sensor = ReadSource("captureengine/sensors/sensor_service.cpp");
    ASSERT_FALSE(engine.empty());
    ASSERT_FALSE(policy.empty());
    ASSERT_FALSE(sensor.empty());

    const auto adapter = ReadSource("runtime/core/recording_owner.cpp");
    EXPECT_NE(adapter.find("children_.Ensure(ce::runtime::HostChild::Sensors)"), std::string::npos);
    // Actual intent/sensor/readiness ordering is exercised by RecordingSessionTest.
    const std::string sensorPolicy = FunctionBody(
        policy, "inline bool ShouldStartSensorProcess", "inline bool HardwareSensorServiceConfigEquals");
    ASSERT_FALSE(sensorPolicy.empty());
    EXPECT_NE(sensorPolicy.find("recordingRequested;"), std::string::npos)
        << "a config reload must not stop display timing during an active recording";
    EXPECT_NE(engine.find("ShouldStartSensorProcess(config, recording_->Snapshot().requested)"), std::string::npos);
    EXPECT_NE(sensor.find("startIntent == RecordingStartIntent::Video ||"), std::string::npos)
        << "the collector must arm from intent before inject capture becomes live";
    EXPECT_NE(engine.find("children_->Service("), std::string::npos)
        << "the exact-timing child must recover during a live recording";
    const auto owner = ReadSource("runtime/children/host_children.cpp");
    EXPECT_NE(owner.find("wanted.sensors"), std::string::npos);
}
