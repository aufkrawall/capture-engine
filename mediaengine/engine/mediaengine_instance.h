#pragma once

// The state of one media pipeline that the C exports and the pipeline's threads share (DR-42).
//
// Every per-pipeline global of mediaengine.dll lives in one MediaEngineInstance. The exports reach it through a
// handle (mediaengine_handles.h); nothing below the exports reads a process global for per-pipeline state, and
// objects receive the instance (or the part they use) explicitly.

#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "common/capture/recording_memory.h"
#include "mediaengine/audio/audio_backend.h"
#include "mediaengine/engine/mediaengine_handles.h"
#include "mediaengine/engine/pipeline_device_lock.h"
#include "mediaengine/video/encoder_auto_probe.h"
#include "mediaengine/video/encoder_texture_export.h"
#include "mediaengine/video/gpu_memory_breakdown.h"
#include "mediaengine/video/retained_yuv_converter.h"
#include "mediaengine/video/source_read_markers.h"

class MediaEngine;

class MediaEngineInstance {
public:
    MediaEngineInstance();
    // Members are released in reverse declaration order: the engine first (its encoder still
    // references the device lock and the source-read sequencer), then the retained converter. The
    // shared device is not released here; MediaEngine_Destroy and ReleaseSharedDevice are the release points.
    ~MediaEngineInstance();
    MediaEngineInstance(const MediaEngineInstance&) = delete;
    MediaEngineInstance& operator=(const MediaEngineInstance&) = delete;

    // Stable for the handle lifetime, including before Init and during codec work.
    ce::RecordingMemory recordingMemory;

    // Input textures a producer renders into directly (DXVK zero-copy), with their own device
    // and leaf locks. The inject thread and the media main loop create and release them
    // without apiMutex; the encoder opens them by handle. Declared after the route it publishes on.
    ce::media::EncoderTextureExport encoderTextures{recordingMemory};

    // Last video encode and fence-wait durations, published by the encoder. Capture
    // threads sample them without apiMutex: a codec call stalled under that lock must
    // not block a capture thread that the stop path joins before acknowledging.
    std::atomic<int64_t> lastVideoEncodeUs{0};
    std::atomic<int64_t> lastVideoFenceWaitUs{0};

    // Serializes engine lifetime/codec operations. Recording-memory retarget and the
    // encoder texture export are independent of it.
    std::recursive_mutex apiMutex;

    // Serializes the immediate context and the encoder device, with the shared device's own lock (pipeline_device_lock.h).
    // Lock order: this, then retainedConverterMutex.
    PipelineDeviceLock d3d11Mutex;

    // Shared D3D11 device and immediate context of the screen-grab and framegrab paths. They exist before
    // Init (MediaEngine_GetD3D11Device), so they belong to the instance, not to the engine.
    ID3D11Device* sharedDevice = nullptr;
    ID3D11DeviceContext* sharedContext = nullptr;

    // Ingress converter of captured frames into the retained reservoir (mediaengine_retained_frame.cpp).
    // It holds a device reference, which is why it is released before the shared device.
    std::mutex retainedConverterMutex;
    uint64_t retainedConversionFailures = 0;
    RetainedYuvConverter retainedConverter;

    // Last capture pool report (MediaEngine_ReportCaptureGpuMemory), read by each encoder's GPU memory log.
    ce::gpu_memory::CaptureGpuGauges captureGauges;

    // Completion of the encoder's GPU reads of inject source slots (source_read_markers.h).
    ce::media::SourceReadSequencer injectSourceReads;

    // Where this pipeline's log lines go (DR-40), set by MediaEngine_Create and never changed.
    MediaEngineLogRoute logRoute;

    // Executable that hosts this pipeline's per-app audio workers (DR-43); empty: this process's executable.
    std::wstring roleHostPath;

    // The devices and the clock this pipeline's audio runs on. Never null; a simulation replaces it before Init.
    std::unique_ptr<ce::audio::AudioBackend> audioBackend = ce::audio::CreateWasapiAudioBackend();
    // Runs what the audio does beside reading (SideTasks::Run); empty: on threads of its own.
    std::function<void(std::function<void()>)> runAudioAside;

    // encoder=auto resolutions remembered for this pipeline's provisional names.
    ce::media::AutoEncoderLastResolutions autoEncoderLastResolutions;

    // The pipeline. Created by Init, reset by Shutdown. Declared last so it is destroyed first.
    std::unique_ptr<MediaEngine> engine;

    // SetAudioOnly before Init latches here; Init applies it to the engine it creates.
    bool pendingAudioOnly = false;

    // SetReplayBuffer before Init latches here; Init applies it to the engine it creates.
    bool pendingReplayBuffer = false;

    // Returns the shared device, creating it on first use (adapter choice follows the engine's config
    // when one exists). Null when creation fails.
    ID3D11Device* GetSharedDevice();

    // Releases the retained converter (under the D3D11 lock), then the shared device and context.
    void ReleaseSharedDevice();

    // Releases the retained converter and its failure count; the next conversion re-creates its kernels.
    void ReleaseRetainedFrameConverter();
};
