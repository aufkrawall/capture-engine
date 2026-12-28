#include "frame_submission_internal.h"

#include "common/capture/frame_queue.h"
#include "captureengine/app/mediaengine_loader.h"

namespace ce::media::submission {

namespace {

VideoFrameSubmissionDesc BindInject(const QueuedFrame& frame, const ce::cursor::CaptureState* cursor,
                                    int64_t startSelectionQpc) {
    // The frame's handles are looked up under its transport generation.
    if (!frame.isShmem && ce::mediaengine_api::MediaEngine_SetInjectTransportGeneration)
        ce::mediaengine_api::MediaEngine_SetInjectTransportGeneration(MediaState().engine, frame.transportGeneration);
    return {
        reinterpret_cast<uint64_t>(frame.sharedHandle), reinterpret_cast<uint64_t>(frame.fenceHandle),
        frame.fenceValue, frame.timestamp, frame.luidLow, frame.luidHigh, frame.sourcePid,
        frame.width, frame.height, frame.format, frame.isHDR, frame.isShmem,
        static_cast<int>(frame.shmemSlot), cursor, startSelectionQpc, frame.captureLeft, frame.captureTop};
}

}  // namespace

InjectVideoPreparation PrepareInject(const QueuedFrame& frame) {
    if (!ce::mediaengine_api::MediaEngine_PrepareInjectVideo)
        return InjectVideoPreparation::Failed;
    const VideoFrameSubmissionDesc desc = BindInject(frame, nullptr, 0);
    return ce::mediaengine_api::MediaEngine_PrepareInjectVideo(MediaState().engine, &desc);
}

FrameSubmissionResultV1 Inject(const QueuedFrame& frame, const ce::cursor::CaptureState* cursor,
                               int64_t startSelectionQpc) {
    const VideoFrameSubmissionDesc desc = BindInject(frame, cursor, startSelectionQpc);
    return detail::Invoke("inject", true, [&](FrameSubmissionResultV1* result) {
        return ce::mediaengine_api::MediaEngine_SubmitFrameWithResultV1 &&
            ce::mediaengine_api::MediaEngine_SubmitFrameWithResultV1(MediaState().engine,
                                                                                          &desc, result);
    });
}

}  // namespace ce::media::submission
