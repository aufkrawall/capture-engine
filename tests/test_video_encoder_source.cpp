#include "test_video_encoder_source_shared.h"

TEST(VideoEncoderSourceTest, CursorShaderCompilesAndCompilerModuleOutlivesReturnedBlobs) {
    const std::string source = ReadCursorRendererSource();
    ASSERT_FALSE(source.empty());

    EXPECT_EQ(source.find("float3 linear ="), std::string::npos);
    EXPECT_NE(source.find("float3 linearRgb ="), std::string::npos);

    const std::string compiler = ce::test_source::ReadLogicalSource(
        ce::test_source::FindSource("mediaengine", "runtime_shader_compiler.cpp"));
    const size_t moduleGuard = compiler.find("ce::ModuleGuard d3dCompiler");
    const size_t vertexBlob = compiler.find("std::vector<ce::ComGuard<ID3DBlob>> blobs", moduleGuard);
    ASSERT_NE(moduleGuard, std::string::npos);
    ASSERT_NE(vertexBlob, std::string::npos);
    EXPECT_LT(moduleGuard, vertexBlob);

    const size_t createResources = source.find("bool CursorRenderer::CreateRenderingResources()");
    ASSERT_NE(createResources, std::string::npos);
    EXPECT_EQ(source.find("FreeLibrary(d3dCompiler)", createResources), std::string::npos);
}

TEST(VideoEncoderSourceTest, RgbConversionShadersUseTheSharedBytecodePreparation) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t function = source.find("bool VideoEncoder::EnsureSwapRBShader()");
    const size_t functionEnd = source.find("ID3D11Texture2D* VideoEncoder::RenderFullscreenCopy", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(functionEnd, std::string::npos);
    const std::string body = source.substr(function, functionEnd - function);

    // Build-time bytecode, or the runtime fallback whose compiler-module/blob
    // lifetime the cursor test above pins in runtime_shader_compiler.cpp; no
    // private compiler copy here (PrecompiledShaderTest covers the behavior).
    EXPECT_NE(body.find("ce::video_color::PrepareShaderBytecode("), std::string::npos);
    EXPECT_EQ(body.find("d3dcompiler_47"), std::string::npos);
    EXPECT_EQ(body.find("ID3DBlob"), std::string::npos);
}

TEST(VideoEncoderSourceTest, PerformanceLogsDoNotMislabelCpuSubmissionAsGpuDuration) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("[PERF] Frame %d:"), std::string::npos);
    EXPECT_NE(source.find("[PERF SUMMARY] Frames=%lld"), std::string::npos);
    EXPECT_NE(source.find("[Framegrab PERF] Frame %d:"), std::string::npos);
    EXPECT_NE(source.find("timing=cpu-wall-or-submit"), std::string::npos);
    EXPECT_EQ(source.find("timing=gpu"), std::string::npos);
}

TEST(VideoEncoderSourceTest, RealTimeGpuPathsNeverUseSleepRetries) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_EQ(source.find("Sleep(2)"), std::string::npos);
    EXPECT_NE(source.find("if (FAILED(hr) && hasSharedAlt)"), std::string::npos);
    EXPECT_NE(source.find("dupTexAlt.addressof()"), std::string::npos);
    EXPECT_EQ(source.find("Sleep(1)"), std::string::npos);
    EXPECT_NE(source.find("lastFrameDeferred.store(true"), std::string::npos);
    EXPECT_NE(source.find("Frame-ring publication uses release/acquire ordering"), std::string::npos);
}

TEST(VideoEncoderSourceTest, PostMuxProbeNeverOutlivesMediaEngineCode) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_EQ(source.find("std::thread probeThread"), std::string::npos);
    EXPECT_EQ(source.find("probeFuture.wait_for"), std::string::npos);
    EXPECT_NE(source.find("Run on the already-owned writer/finalizer thread"), std::string::npos);
    const std::string probe = ce::test_source::ReadFile(ce::test_source::FindSource("mediaengine", "post_mux_probe.cpp"));
    EXPECT_NE(probe.find("probeCtx->interrupt_callback.callback = PostMuxProbeInterrupt"), std::string::npos);
    EXPECT_NE(probe.find("kPostMuxProbeMaxPackets"), std::string::npos);
    EXPECT_EQ(probe.find("std::thread"), std::string::npos);
}

TEST(VideoEncoderSourceTest, EveryCfrSubmissionAdvancesOneContiguousPacketTick) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    // The internal header carries the prototype; anchor on the definition.
    const size_t function = source.rfind("int64_t ComputeTargetVideoPts");
    const size_t nextFunction = source.find("bool IsConfiguredNvencLookaheadActive", function);
    ASSERT_NE(function, std::string::npos);
    ASSERT_NE(nextFunction, std::string::npos);
    const std::string body = source.substr(function, nextFunction - function);
    EXPECT_NE(body.find("if (useExplicitCfrTimeline)"), std::string::npos);
    EXPECT_EQ(body.find("ComputeCfrFrameIndexForElapsedUs"), std::string::npos);
    const std::string contiguousCall = "ce::time::NextOutputFrame(ce::time::FrameIndex{lastAssignedVideoPts}).count()";
    const size_t firstCall = body.find(contiguousCall);
    const size_t secondCall = body.find(contiguousCall, firstCall + 1);
    ASSERT_NE(firstCall, std::string::npos);
    ASSERT_NE(secondCall, std::string::npos);
    EXPECT_EQ(body.find(contiguousCall, secondCall + 1), std::string::npos);
}

TEST(VideoEncoderSourceTest, CaptureSourceTransitionDropsCachedVisualContent) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t reset = source.find("void VideoEncoder::ResetRepeatFrameCache()");
    ASSERT_NE(reset, std::string::npos);
    const size_t end = source.find("bool VideoEncoder::WasLastFrameDeferred", reset);
    ASSERT_NE(end, std::string::npos);
    const std::string body = source.substr(reset, end - reset);
    EXPECT_NE(body.find("repeatFrameTexture->Release()"), std::string::npos);
    EXPECT_NE(body.find("InvalidateRepeatSourceFrameTexture()"), std::string::npos);
    EXPECT_EQ(source.find("cachedRepeatPacket_"), std::string::npos);
    EXPECT_EQ(source.find("av_packet_ref(repeatPkt"), std::string::npos);
}

TEST(VideoEncoderSourceTest, Av1NvencSafetyOptionsOverrideCustomOptionsBeforeCodecOpen) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t configure = source.find("bool VideoEncoder::ConfigureAndOpenCodec()");
    const size_t customApply = source.find("for (const auto& option : optionPlan.customOptions)", configure);
    const size_t requiredApply = source.find("for (const auto& option : optionPlan.requiredOptions)", customApply);
    const size_t codecOpen = source.find("avcodec_open2(codecCtx, codec, &opts)", requiredApply);
    ASSERT_NE(customApply, std::string::npos);
    ASSERT_NE(requiredApply, std::string::npos);
    ASSERT_NE(codecOpen, std::string::npos);
    EXPECT_LT(customApply, requiredApply);
    EXPECT_LT(requiredApply, codecOpen);
    EXPECT_EQ(source.find("repeat_pps"), std::string::npos);
}

TEST(VideoEncoderSourceTest, VideoProcessorOutputsAreOwnedByFfmpegHardwareFrames) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("framesHw->BindFlags |= D3D11_BIND_RENDER_TARGET"), std::string::npos);
    EXPECT_NE(source.find("ce::media::GetEncoderPoolFrame(d3d11FramesCtx, outputFrame)"), std::string::npos);
    // Every pool frame goes through the helper: a raw call after a pre-set reference leaks the pool and its
    // device (encoder_pool_frame.h).
    EXPECT_EQ(source.find("av_hwframe_get_buffer(d3d11FramesCtx"), std::string::npos);
    EXPECT_EQ(source.find("hw_frames_ctx = av_buffer_ref(d3d11FramesCtx)"), std::string::npos);
    EXPECT_NE(source.find("VideoProcessorBlt(videoProcessor, outputView, 0, 1, &vpStream)"), std::string::npos);
    EXPECT_NE(source.find("outputViewCache.push_back({outputTexture, outputArraySlice, outputView})"),
              std::string::npos);
    EXPECT_EQ(source.find("nv12StagingTextures"), std::string::npos);
    EXPECT_EQ(source.find("av_buffer_create(reinterpret_cast<uint8_t*>(nv12Tex)"), std::string::npos);
}

TEST(VideoEncoderSourceTest, QuickSyncDerivesOneVplSurfacesDirectlyFromCaptureD3D11Frames) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("av_hwdevice_ctx_create_derived(&hwDeviceCtx, AV_HWDEVICE_TYPE_QSV, d3d11DeviceCtx"),
              std::string::npos);
    EXPECT_NE(source.find("av_hwframe_ctx_create_derived(&hwFramesCtx, AV_PIX_FMT_QSV, hwDeviceCtx, d3d11FramesCtx"),
              std::string::npos);
    EXPECT_NE(source.find("av_hwframe_map(qsvFrame, d3d11Frame, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT)"),
              std::string::npos);
    EXPECT_NE(source.find("resolved.codecPixFmt = UsesQsvHardwareFrames(config.encoder) ? AV_PIX_FMT_QSV"),
              std::string::npos);
    EXPECT_GE(CountOccurrences(source, "PrepareEncoderInputFrame(d3d11Frame)"), 3u);
    EXPECT_EQ(source.find("av_hwframe_transfer_data"), std::string::npos);
    EXPECT_NE(source.find("no CPU transfer"), std::string::npos);
}

TEST(VideoEncoderSourceTest, HdrFramesCarryBackendNeutralStaticMetadata) {
    const std::string source = ReadVideoEncoderSource();
    const std::string metadata = ReadVideoMetadataSource();
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(metadata.empty());

    const size_t configureMetadata = source.find("AddNominalHdrMetadataToCodecContext");
    const size_t openCodec = source.find("avcodec_open2(codecCtx", configureMetadata);
    ASSERT_NE(configureMetadata, std::string::npos);
    ASSERT_NE(openCodec, std::string::npos);
    EXPECT_LT(configureMetadata, openCodec);
    EXPECT_NE(source.find("AddNominalHdrMetadataToCodecParameters"), std::string::npos);
    EXPECT_NE(source.find("NormalizeHdrCodecExtradata"), std::string::npos);
    EXPECT_NE(source.find("NormalizeHdrPacketMetadata"), std::string::npos);
    EXPECT_NE(source.find("NormalizeHdrPacketIfNeeded"), std::string::npos);
    EXPECT_NE(metadata.find("av_packet_get_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA"), std::string::npos);
    EXPECT_NE(metadata.find("av_mastering_display_metadata_create_side_data(frame)"), std::string::npos);
    EXPECT_NE(metadata.find("av_content_light_metadata_create_side_data(frame)"), std::string::npos);
    EXPECT_NE(metadata.find("mastering->display_primaries[0][0] = av_make_q(17, 25)"), std::string::npos);
    EXPECT_NE(metadata.find("mastering->has_primaries = 1"), std::string::npos);
    EXPECT_NE(metadata.find("mastering->has_luminance = 1"), std::string::npos);
    EXPECT_NE(metadata.find("light->MaxCLL = nominalPeakNits"), std::string::npos);
    EXPECT_NE(metadata.find("light->MaxFALL = nominalPeakNits"), std::string::npos);
    EXPECT_NE(metadata.find("AV_PKT_DATA_MASTERING_DISPLAY_METADATA"), std::string::npos);
    EXPECT_NE(metadata.find("AV_PKT_DATA_CONTENT_LIGHT_LEVEL"), std::string::npos);
    EXPECT_NE(source.find("av_frame_copy_props(qsvFrame, d3d11Frame)"), std::string::npos);
}

TEST(VideoEncoderSourceTest, MetadataDurationDiagnosticsRunAfterTrailerAndIgnoreUnavailableFields) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t syncFinalize = source.find("[VideoEncoder] Sync Stop: Finalizing file...");
    const size_t syncTrailer = source.find("av_write_trailer(fmtCtx)", syncFinalize);
    const size_t syncSummary = source.find("LogFinalDurationSummary(fmtCtx", syncTrailer);
    ASSERT_NE(syncFinalize, std::string::npos);
    ASSERT_NE(syncTrailer, std::string::npos);
    ASSERT_NE(syncSummary, std::string::npos);
    EXPECT_LT(syncTrailer, syncSummary);

    const size_t asyncFinalize = source.find("[VideoEncoder] Async Finalize: Writing Trailer...");
    const size_t asyncTrailer = source.find("av_write_trailer(fmtCtx)", asyncFinalize);
    const size_t asyncSummary = source.find("LogFinalDurationSummary(fmtCtx", asyncTrailer);
    ASSERT_NE(asyncFinalize, std::string::npos);
    ASSERT_NE(asyncTrailer, std::string::npos);
    ASSERT_NE(asyncSummary, std::string::npos);
    EXPECT_LT(asyncTrailer, asyncSummary);

    EXPECT_NE(source.find("const bool metadataComplete"), std::string::npos);
    EXPECT_NE(source.find("Final in-memory AVStream durations are incomplete"), std::string::npos);
}

TEST(VideoEncoderSourceTest, VideoProcessorUsesOneDeterministicPrecompositedRgbStream) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("VideoProcessorSetStreamFrameFormat(videoProcessor, 0, "
                          "D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE)"),
              std::string::npos);
    EXPECT_NE(source.find("VideoProcessorSetStreamAutoProcessingMode(videoProcessor, 0, FALSE)"), std::string::npos);
    EXPECT_NE(source.find("[VideoProcessor] Deterministic single-stream processing"), std::string::npos);
    EXPECT_EQ(source.find("VideoProcessorSetStreamFrameFormat(videoProcessor, 1"), std::string::npos);
    EXPECT_EQ(source.find("VideoProcessorSetStreamAutoProcessingMode(videoProcessor, 1"), std::string::npos);
    EXPECT_EQ(source.find("VideoProcessorSetStreamAlpha"), std::string::npos);
    EXPECT_EQ(source.find("streams[1]"), std::string::npos);
}

TEST(VideoEncoderSourceTest, CursorPrecompositionBacksUpOnlyTouchedRgbRegionOnNormalCaptureSurfaces) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("PrepareVideoProcessorCursorInput(preparedFaceCameraSource, overlayCursor"),
              std::string::npos);
    EXPECT_NE(source.find("(sourceDesc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0"), std::string::npos);
    EXPECT_NE(source.find("CopySubresourceRegion(cursorRestoreTexture, 0, 0, 0, 0, source"), std::string::npos);
    // The cursor and face-camera restores share overlay_source_restore.h.
    const std::string restore = ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "mediaengine" /
                                                                   "video" / "overlay_source_restore.h");
    EXPECT_NE(restore.find("CopySubresourceRegion(target, 0, destinationX, destinationY, 0, backup"),
              std::string::npos);
    EXPECT_NE(source.find("Point RGB precomposition before VP active"), std::string::npos);
    EXPECT_NE(source.find("VideoProcessorBlt(videoProcessor, outputView, 0, 1, &vpStream)"), std::string::npos);
}

TEST(VideoEncoderSourceTest, CursorPrecompositionFailureNeverFailsVideoConversion) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t prepare = source.find("bool VideoEncoder::PrepareVideoProcessorCursorInput");
    ASSERT_NE(prepare, std::string::npos);
    const size_t preparedSource = source.find("*preparedSource = source;", prepare);
    ASSERT_NE(preparedSource, std::string::npos);
    const size_t convert = source.find("bool VideoEncoder::ConvertBGRAtoNV12", preparedSource);
    ASSERT_NE(convert, std::string::npos);
    const std::string cursorBody = source.substr(preparedSource, convert - preparedSource);

    EXPECT_EQ(cursorBody.find("return false;"), std::string::npos);
    EXPECT_NE(cursorBody.find("video conversion continues without this"), std::string::npos);
}

TEST(VideoEncoderSourceTest, DirectRgbHdrCursorUsesTheQueriedWindowsSdrWhiteLevel) {
    const std::string source = ReadVideoEncoderSource();
    ASSERT_FALSE(source.empty());

    const size_t prepare = source.find("bool VideoEncoder::PrepareD3D11TextureForEncode");
    const size_t cache = source.find("bool VideoEncoder::CacheRepeatFrameTexture", prepare);
    ASSERT_NE(prepare, std::string::npos);
    ASSERT_NE(cache, std::string::npos);
    const std::string body = source.substr(prepare, cache - prepare);

    EXPECT_NE(body.find("cursorColorMode == CursorColorMode::Sdr ? 80.0f : sdrWhiteNits"), std::string::npos);
    EXPECT_NE(body.find("cursorCaptureState, cursorColorMode, cursorPaperWhiteNits"), std::string::npos);
}

TEST(VideoEncoderSourceTest, CursorColorCalibrationAndRepeatRenderingAreDiagnosable) {
    const std::string encoderSource = ReadVideoEncoderSource();
    const std::string rendererSource = ReadCursorRendererSource();
    ASSERT_FALSE(encoderSource.empty());
    ASSERT_FALSE(rendererSource.empty());

    EXPECT_NE(rendererSource.find("std::clamp(std::isfinite(paperWhiteNits)"), std::string::npos);
    EXPECT_NE(rendererSource.find("[Cursor Color] SDR cursor mapping"), std::string::npos);
    EXPECT_NE(rendererSource.find("calibration=%s alpha=straight"), std::string::npos);
    EXPECT_NE(encoderSource.find("overlayAwareRepeatRenderCount++;"), std::string::npos);
    EXPECT_NE(encoderSource.find("overlayAwareRepeatRenders=%lld"), std::string::npos);
}

TEST(VideoEncoderSourceTest, HdrScRgbIsConvertedDirectlyToDeterministicP010) {
    const std::string source = ReadVideoEncoderSource();
    const std::string shader = ReadVideoColorShaderSource();
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(shader.empty());

    EXPECT_NE(shader.find("float3 ScRgbToHdr10(float3 scRgb)"), std::string::npos);
    EXPECT_NE(shader.find("rec2020.r * 80.0"), std::string::npos);
    EXPECT_NE(shader.find("LinearNitsToPQ"), std::string::npos);
    EXPECT_NE(shader.find("colorTransform == 2"), std::string::npos);
    EXPECT_NE(shader.find("float3 PqP2020ToYcbcr(float3 rgb)"), std::string::npos);
    EXPECT_NE(shader.find("64.0 + 876.0 * y"), std::string::npos);
    EXPECT_NE(shader.find("512.0 + 896.0 * cb"), std::string::npos);
    EXPECT_NE(shader.find("512.0 + 896.0 * cr"), std::string::npos);
    EXPECT_NE(shader.find("float4 PS_P010Y"), std::string::npos);
    EXPECT_NE(shader.find("float4 PS_P010UV"), std::string::npos);

    const size_t conversion = source.find("bool VideoEncoder::ConvertBGRAtoNV12");
    const size_t directP010 = source.find("ConvertRgbWithShaders(preparedCursorSource", conversion);
    const size_t inputView = source.find("CreateVideoProcessorInputView(vpInputTexture", conversion);
    ASSERT_NE(conversion, std::string::npos);
    ASSERT_NE(directP010, std::string::npos);
    ASSERT_NE(inputView, std::string::npos);
    EXPECT_LT(directP010, inputView);
    EXPECT_NE(source.find("DrawHdrRgb10ToP010("), std::string::npos);
    EXPECT_NE(source.find("driverVP=0 cpuWait=0"), std::string::npos);
    EXPECT_NE(source.find("refusing the driver VideoProcessor PQ fallback"), std::string::npos);
    EXPECT_EQ(source.find("HDR conversion requires ID3D11VideoContext1 color-space control"), std::string::npos);
}

TEST(VideoEncoderSourceTest, HdrP010UsesRec2100TopLeftChromaWithoutAnSdrPhaseShift) {
    const std::string source = ReadVideoEncoderSource();
    const std::string shader = ReadVideoColorShaderSource();
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(shader.empty());

    EXPECT_NE(source.find("outputIsHDR ? AVCHROMA_LOC_TOPLEFT : AVCHROMA_LOC_LEFT"), std::string::npos);
    EXPECT_NE(shader.find("float2 topLeftPhase = input.uv - outputInvSize"), std::string::npos);
    EXPECT_NE(shader.find("topLeftPhase + float2(outputInvSize.x, 0.0)"), std::string::npos);
    EXPECT_NE(shader.find("topLeftPhase + float2(0.0, outputInvSize.y)"), std::string::npos);
    EXPECT_NE(shader.find("topLeftPhase + outputInvSize"), std::string::npos);
    EXPECT_EQ(shader.find("float2 halfPixel = outputInvSize * 0.5"), std::string::npos);
}

TEST(VideoEncoderSourceTest, ExplicitBt709ToneMapsHdrBeforeSdrVideoProcessorConversion) {
    const std::string source = ReadVideoEncoderSource();
    const std::string shader = ReadVideoColorShaderSource();
    ASSERT_FALSE(source.empty());
    ASSERT_FALSE(shader.empty());

    EXPECT_NE(source.find("const bool outputIsHDR = ShouldEncodeHdrOutput()"), std::string::npos);
    EXPECT_NE(source.find("color_space=bt709 explicitly requests SDR"), std::string::npos);
    EXPECT_NE(source.find("QuerySdrWhiteLevelNits"), std::string::npos);
    EXPECT_NE(source.find("DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL"), std::string::npos);
    EXPECT_NE(source.find("[HDR->SDR] Whole-frame shader tone map active"), std::string::npos);
    EXPECT_NE(shader.find("float3 AbsoluteNitsToSdr(float3 rec709Nits)"), std::string::npos);
    EXPECT_NE(shader.find("lerp(lum.xxx, rgb, saturate(chromaScale))"), std::string::npos);
    EXPECT_NE(shader.find("float3 ScRgbToSdr(float3 scRgb)"), std::string::npos);
    EXPECT_NE(shader.find("float3 Hdr10ToSdr(float3 pqRec2020)"), std::string::npos);
    EXPECT_NE(shader.find("colorTransform == 3"), std::string::npos);
    EXPECT_NE(shader.find("colorTransform == 4"), std::string::npos);
    EXPECT_NE(shader.find("c.a = 1.0"), std::string::npos);
    EXPECT_NE(source.find("passes=1 intermediate=RGB10 gamut=luminance-preserving"), std::string::npos);
    EXPECT_NE(source.find("frameAlpha=opaque"), std::string::npos);
}

TEST(VideoEncoderSourceTest, RgbColorConversionShaderCompilesForRuntimeProfiles) {
    HMODULE compilerModule = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ASSERT_NE(compilerModule, nullptr);

    using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                          LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = reinterpret_cast<D3DCompileFn>(GetProcAddress(compilerModule, "D3DCompile"));
    ASSERT_NE(compile, nullptr);

    struct ShaderProfile {
        const char* entry;
        const char* target;
    };
    const ShaderProfile profiles[] = {{"VS_Main", "vs_4_0"},  {"PS_Main", "ps_4_0"},   {"PS_P010Y", "ps_4_0"},
                                      {"PS_P010UV", "ps_4_0"}, {"PS_YuvY", "ps_4_0"}, {"PS_YuvUV", "ps_4_0"}};
    for (const ShaderProfile& profile : profiles) {
        ID3DBlob* blob = nullptr;
        ID3DBlob* errors = nullptr;
        const HRESULT hr = compile(ce::video_color::kRgbColorConversionShaderSource,
                                   sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                   nullptr, profile.entry, profile.target, 0, 0, &blob, &errors);
        const std::string diagnostic =
            errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "";
        if (errors) {
            errors->Release();
        }
        if (blob) {
            blob->Release();
        }
        EXPECT_TRUE(SUCCEEDED(hr)) << profile.entry << "/" << profile.target << ": " << diagnostic;
    }

    FreeLibrary(compilerModule);
}

TEST(VideoEncoderSourceTest, ForcedSdrToneMapPlacesConfiguredPaperWhiteAtSdrHeadroomAndForcesOpaqueOutput) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D_FEATURE_LEVEL featureLevel = {};
    const HRESULT deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                                device.addressof(), &featureLevel, context.addressof());
    ASSERT_TRUE(SUCCEEDED(deviceHr)) << std::hex << deviceHr;
    ASSERT_GE(featureLevel, D3D_FEATURE_LEVEL_11_0);

    constexpr float kSdrWhiteNits = 203.0f;
    const float sourcePixel[4] = {kSdrWhiteNits / 80.0f, kSdrWhiteNits / 80.0f, kSdrWhiteNits / 80.0f, 0.0f};
    D3D11_TEXTURE2D_DESC sourceDesc = {};
    sourceDesc.Width = 1;
    sourceDesc.Height = 1;
    sourceDesc.MipLevels = 1;
    sourceDesc.ArraySize = 1;
    sourceDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sourceDesc.SampleDesc.Count = 1;
    sourceDesc.Usage = D3D11_USAGE_IMMUTABLE;
    sourceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sourceData = {};
    sourceData.pSysMem = sourcePixel;
    sourceData.SysMemPitch = sizeof(sourcePixel);
    ce::ComGuard<ID3D11Texture2D> sourceTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&sourceDesc, &sourceData, sourceTexture.addressof())));

    D3D11_TEXTURE2D_DESC outputDesc = sourceDesc;
    outputDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ce::ComGuard<ID3D11Texture2D> outputTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&outputDesc, nullptr, outputTexture.addressof())));
    ce::ComGuard<ID3D11ShaderResourceView> sourceView;
    ce::ComGuard<ID3D11RenderTargetView> outputView;
    ASSERT_TRUE(SUCCEEDED(device->CreateShaderResourceView(sourceTexture.get(), nullptr, sourceView.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreateRenderTargetView(outputTexture.get(), nullptr, outputView.addressof())));

    ce::ComGuard<ID3DBlob> vertexBlob;
    ce::ComGuard<ID3DBlob> pixelBlob;
    ce::ComGuard<ID3DBlob> errors;
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "VS_Main", "vs_4_0", 0, 0, vertexBlob.addressof(), errors.addressof())));
    errors.reset();
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "PS_Main", "ps_4_0", 0, 0, pixelBlob.addressof(), errors.addressof())));
    ce::ComGuard<ID3D11VertexShader> vertexShader;
    ce::ComGuard<ID3D11PixelShader> pixelShader;
    ASSERT_TRUE(SUCCEEDED(device->CreateVertexShader(vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize(),
                                                     nullptr, vertexShader.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreatePixelShader(pixelBlob->GetBufferPointer(), pixelBlob->GetBufferSize(), nullptr,
                                                    pixelShader.addressof())));

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_SAMPLER_DESC samplerDesc = {};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ce::ComGuard<ID3D11SamplerState> sampler;
    ASSERT_TRUE(SUCCEEDED(device->CreateSamplerState(&samplerDesc, sampler.addressof())));
    struct CopyConstants {
        uint32_t colorTransform;
        uint32_t padding;
        float outputInvWidth;
        float outputInvHeight;
        float reserved;
        float sdrWhiteNits;
        float padding2[2];
    };
    const CopyConstants constants = {3, 0, 1.0f, 1.0f, 0.0f, kSdrWhiteNits, {0.0f, 0.0f}};
    D3D11_BUFFER_DESC constantsDesc = {};
    constantsDesc.ByteWidth = sizeof(constants);
    constantsDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantsData = {};
    constantsData.pSysMem = &constants;
    ce::ComGuard<ID3D11Buffer> constantsBuffer;
    ASSERT_TRUE(SUCCEEDED(device->CreateBuffer(&constantsDesc, &constantsData, constantsBuffer.addressof())));

    D3D11_VIEWPORT viewport = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* outputViewRaw = outputView.get();
    ID3D11ShaderResourceView* sourceViewRaw = sourceView.get();
    ID3D11SamplerState* samplerRaw = sampler.get();
    ID3D11Buffer* constantsRaw = constantsBuffer.get();
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, &outputViewRaw, nullptr);
    context->VSSetShader(vertexShader.get(), nullptr, 0);
    context->PSSetShader(pixelShader.get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &sourceViewRaw);
    context->PSSetSamplers(0, 1, &samplerRaw);
    context->PSSetConstantBuffers(0, 1, &constantsRaw);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->OMSetRenderTargets(1, &nullRtv, nullptr);
    context->PSSetShaderResources(0, 1, &nullSrv);

    D3D11_TEXTURE2D_DESC stagingDesc = outputDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ce::ComGuard<ID3D11Texture2D> stagingTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.addressof())));
    context->CopyResource(stagingTexture.get(), outputTexture.get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    ASSERT_TRUE(SUCCEEDED(context->Map(stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped)));
    const uint32_t packed = *static_cast<const uint32_t*>(mapped.pData);
    context->Unmap(stagingTexture.get(), 0);

    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    const int red = packed & 0x3ff;
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    const int green = (packed >> 10) & 0x3ff;
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    const int blue = (packed >> 20) & 0x3ff;
    // Extended Reinhard (203-nit diffuse white -> 1000-nit peak): linear ~0.5206 -> sRGB ~0.7488 -> 766/1023.
    EXPECT_NEAR(red, 766, 2);
    EXPECT_NEAR(green, 766, 2);
    EXPECT_NEAR(blue, 766, 2);
    EXPECT_EQ(packed >> 30, 3u);
}

TEST(VideoEncoderSourceTest, ForcedSdrPackedHdr10OverlayGreenRemainsColoredAndOpaque) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D_FEATURE_LEVEL featureLevel = {};
    const HRESULT deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                                device.addressof(), &featureLevel, context.addressof());
    ASSERT_TRUE(SUCCEEDED(deviceHr)) << std::hex << deviceHr;
    ASSERT_GE(featureLevel, D3D_FEATURE_LEVEL_11_0);

    constexpr float kSdrWhiteNits = 320.0f;
    constexpr uint32_t kHdr10OverlayGreen = 0x18c9ea0du;
    D3D11_TEXTURE2D_DESC sourceDesc = {};
    sourceDesc.Width = 1;
    sourceDesc.Height = 1;
    sourceDesc.MipLevels = 1;
    sourceDesc.ArraySize = 1;
    sourceDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    sourceDesc.SampleDesc.Count = 1;
    sourceDesc.Usage = D3D11_USAGE_IMMUTABLE;
    sourceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sourceData = {};
    sourceData.pSysMem = &kHdr10OverlayGreen;
    sourceData.SysMemPitch = sizeof(kHdr10OverlayGreen);
    ce::ComGuard<ID3D11Texture2D> sourceTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&sourceDesc, &sourceData, sourceTexture.addressof())));

    D3D11_TEXTURE2D_DESC outputDesc = sourceDesc;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ce::ComGuard<ID3D11Texture2D> outputTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&outputDesc, nullptr, outputTexture.addressof())));
    ce::ComGuard<ID3D11ShaderResourceView> sourceView;
    ce::ComGuard<ID3D11RenderTargetView> outputView;
    ASSERT_TRUE(SUCCEEDED(device->CreateShaderResourceView(sourceTexture.get(), nullptr, sourceView.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreateRenderTargetView(outputTexture.get(), nullptr, outputView.addressof())));

    ce::ComGuard<ID3DBlob> vertexBlob;
    ce::ComGuard<ID3DBlob> pixelBlob;
    ce::ComGuard<ID3DBlob> errors;
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "VS_Main", "vs_4_0", 0, 0, vertexBlob.addressof(), errors.addressof())));
    errors.reset();
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "PS_Main", "ps_4_0", 0, 0, pixelBlob.addressof(), errors.addressof())));
    ce::ComGuard<ID3D11VertexShader> vertexShader;
    ce::ComGuard<ID3D11PixelShader> pixelShader;
    ASSERT_TRUE(SUCCEEDED(device->CreateVertexShader(vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize(),
                                                     nullptr, vertexShader.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreatePixelShader(pixelBlob->GetBufferPointer(), pixelBlob->GetBufferSize(), nullptr,
                                                    pixelShader.addressof())));

// NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_SAMPLER_DESC samplerDesc = {};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ce::ComGuard<ID3D11SamplerState> sampler;
    ASSERT_TRUE(SUCCEEDED(device->CreateSamplerState(&samplerDesc, sampler.addressof())));
    struct CopyConstants {
        uint32_t colorTransform;
        uint32_t padding;
        float outputInvWidth;
        float outputInvHeight;
        float reserved;
        float sdrWhiteNits;
        float padding2[2];
    };
    const CopyConstants constants = {4, 0, 1.0f, 1.0f, 0.0f, kSdrWhiteNits, {0.0f, 0.0f}};
    D3D11_BUFFER_DESC constantsDesc = {};
    constantsDesc.ByteWidth = sizeof(constants);
    constantsDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantsData = {};
    constantsData.pSysMem = &constants;
    ce::ComGuard<ID3D11Buffer> constantsBuffer;
    ASSERT_TRUE(SUCCEEDED(device->CreateBuffer(&constantsDesc, &constantsData, constantsBuffer.addressof())));

    D3D11_VIEWPORT viewport = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* outputViewRaw = outputView.get();
    ID3D11ShaderResourceView* sourceViewRaw = sourceView.get();
    ID3D11SamplerState* samplerRaw = sampler.get();
    ID3D11Buffer* constantsRaw = constantsBuffer.get();
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, &outputViewRaw, nullptr);
    context->VSSetShader(vertexShader.get(), nullptr, 0);
    context->PSSetShader(pixelShader.get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &sourceViewRaw);
    context->PSSetSamplers(0, 1, &samplerRaw);
    context->PSSetConstantBuffers(0, 1, &constantsRaw);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->OMSetRenderTargets(1, &nullRtv, nullptr);
    context->PSSetShaderResources(0, 1, &nullSrv);

    D3D11_TEXTURE2D_DESC stagingDesc = outputDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ce::ComGuard<ID3D11Texture2D> stagingTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.addressof())));
    context->CopyResource(stagingTexture.get(), outputTexture.get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    ASSERT_TRUE(SUCCEEDED(context->Map(stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped)));
    const uint32_t packed = *static_cast<const uint32_t*>(mapped.pData);
    context->Unmap(stagingTexture.get(), 0);

    // Extended Reinhard maxRGB with BT.2408 203-nit HDR10 diffuse white maps 320-nit green to ~846/1023 without chroma washout.
    EXPECT_NEAR(static_cast<int>(packed & 0x3ff), 0, 2);
    EXPECT_NEAR(static_cast<int>((packed >> 10) & 0x3ff), 846, 2);
    EXPECT_NEAR(static_cast<int>((packed >> 20) & 0x3ff), 4, 2);
    EXPECT_EQ(packed >> 30, 3u);
}

TEST(VideoEncoderSourceTest, ForcedSdrToneMapPreservesHighlightHeadroomAboveFourHundredNits) {
    ce::ComGuard<ID3D11Device> device;
    ce::ComGuard<ID3D11DeviceContext> context;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D_FEATURE_LEVEL featureLevel = {};
    const HRESULT deviceHr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                                device.addressof(), &featureLevel, context.addressof());
    ASSERT_TRUE(SUCCEEDED(deviceHr)) << std::hex << deviceHr;
    ASSERT_GE(featureLevel, D3D_FEATURE_LEVEL_11_0);

    // Two pixels in scRGB: 500 nits (6.25 * 80) and 1000 nits (12.5 * 80).
    // Under the prior BT.2390 curve, 500 nits collapsed to ~1013/1023 (10 steps below peak).
    // Extended Reinhard leaves >100 10-bit steps (~919/1023 vs 1023/1023) so bright sunlit
    // highlights retain texture and contrast.
    constexpr float kSdrWhiteNits = 203.0f;
    const float sourcePixels[8] = {6.25f, 6.25f, 6.25f, 1.0f, 12.5f, 12.5f, 12.5f, 1.0f};
    D3D11_TEXTURE2D_DESC sourceDesc = {};
    sourceDesc.Width = 2;
    sourceDesc.Height = 1;
    sourceDesc.MipLevels = 1;
    sourceDesc.ArraySize = 1;
    sourceDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    sourceDesc.SampleDesc.Count = 1;
    sourceDesc.Usage = D3D11_USAGE_IMMUTABLE;
    sourceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sourceData = {};
    sourceData.pSysMem = sourcePixels;
    sourceData.SysMemPitch = sizeof(sourcePixels);
    ce::ComGuard<ID3D11Texture2D> sourceTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&sourceDesc, &sourceData, sourceTexture.addressof())));

    D3D11_TEXTURE2D_DESC outputDesc = sourceDesc;
    outputDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    outputDesc.Usage = D3D11_USAGE_DEFAULT;
    outputDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ce::ComGuard<ID3D11Texture2D> outputTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&outputDesc, nullptr, outputTexture.addressof())));
    ce::ComGuard<ID3D11ShaderResourceView> sourceView;
    ce::ComGuard<ID3D11RenderTargetView> outputView;
    ASSERT_TRUE(SUCCEEDED(device->CreateShaderResourceView(sourceTexture.get(), nullptr, sourceView.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreateRenderTargetView(outputTexture.get(), nullptr, outputView.addressof())));

    ce::ComGuard<ID3DBlob> vertexBlob;
    ce::ComGuard<ID3DBlob> pixelBlob;
    ce::ComGuard<ID3DBlob> errors;
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "VS_Main", "vs_4_0", 0, 0, vertexBlob.addressof(), errors.addressof())));
    errors.reset();
    ASSERT_TRUE(SUCCEEDED(D3DCompile(ce::video_color::kRgbColorConversionShaderSource,
                                     sizeof(ce::video_color::kRgbColorConversionShaderSource) - 1, nullptr, nullptr,
                                     nullptr, "PS_Main", "ps_4_0", 0, 0, pixelBlob.addressof(), errors.addressof())));
    ce::ComGuard<ID3D11VertexShader> vertexShader;
    ce::ComGuard<ID3D11PixelShader> pixelShader;
    ASSERT_TRUE(SUCCEEDED(device->CreateVertexShader(vertexBlob->GetBufferPointer(), vertexBlob->GetBufferSize(),
                                                     nullptr, vertexShader.addressof())));
    ASSERT_TRUE(SUCCEEDED(device->CreatePixelShader(pixelBlob->GetBufferPointer(), pixelBlob->GetBufferSize(), nullptr,
                                                    pixelShader.addressof())));

    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; enum fields are assigned before use
    D3D11_SAMPLER_DESC samplerDesc = {};
    samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ce::ComGuard<ID3D11SamplerState> sampler;
    ASSERT_TRUE(SUCCEEDED(device->CreateSamplerState(&samplerDesc, sampler.addressof())));
    struct CopyConstants {
        uint32_t colorTransform;
        uint32_t padding;
        float outputInvWidth;
        float outputInvHeight;
        float reserved;
        float sdrWhiteNits;
        float padding2[2];
    };
    const CopyConstants constants = {3, 0, 0.5f, 1.0f, 0.0f, kSdrWhiteNits, {0.0f, 0.0f}};
    D3D11_BUFFER_DESC constantsDesc = {};
    constantsDesc.ByteWidth = sizeof(constants);
    constantsDesc.Usage = D3D11_USAGE_IMMUTABLE;
    constantsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA constantsData = {};
    constantsData.pSysMem = &constants;
    ce::ComGuard<ID3D11Buffer> constantsBuffer;
    ASSERT_TRUE(SUCCEEDED(device->CreateBuffer(&constantsDesc, &constantsData, constantsBuffer.addressof())));

    D3D11_VIEWPORT viewport = {0.0f, 0.0f, 2.0f, 1.0f, 0.0f, 1.0f};
    ID3D11RenderTargetView* outputViewRaw = outputView.get();
    ID3D11ShaderResourceView* sourceViewRaw = sourceView.get();
    ID3D11SamplerState* samplerRaw = sampler.get();
    ID3D11Buffer* constantsRaw = constantsBuffer.get();
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, &outputViewRaw, nullptr);
    context->VSSetShader(vertexShader.get(), nullptr, 0);
    context->PSSetShader(pixelShader.get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &sourceViewRaw);
    context->PSSetSamplers(0, 1, &samplerRaw);
    context->PSSetConstantBuffers(0, 1, &constantsRaw);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    ID3D11RenderTargetView* nullRtv = nullptr;
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context->OMSetRenderTargets(1, &nullRtv, nullptr);
    context->PSSetShaderResources(0, 1, &nullSrv);

    D3D11_TEXTURE2D_DESC stagingDesc = outputDesc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ce::ComGuard<ID3D11Texture2D> stagingTexture;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.addressof())));
    context->CopyResource(stagingTexture.get(), outputTexture.get());
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    ASSERT_TRUE(SUCCEEDED(context->Map(stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped)));
    const auto* packed = static_cast<const uint32_t*>(mapped.pData);
    const int highlight500 = static_cast<int>(packed[0] & 0x3ff);
    const int peak1000 = static_cast<int>(packed[1] & 0x3ff);
    context->Unmap(stagingTexture.get(), 0);

    EXPECT_NEAR(highlight500, 919, 2);
    EXPECT_EQ(peak1000, 1023);
    EXPECT_GE(peak1000 - highlight500, 100);
}
