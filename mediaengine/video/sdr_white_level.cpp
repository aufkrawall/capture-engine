#include "sdr_white_level.h"

#include <algorithm>
#include <utility>

#include "video_encoder_internal.h"

SdrWhiteLevel::SdrWhiteLevel()
    : SdrWhiteLevel([](HMONITOR monitor, float* nits) {
          ULONG rawLevel = 0;
          return QuerySdrWhiteLevelNits(monitor, nits, &rawLevel);
      }) {}

SdrWhiteLevel::SdrWhiteLevel(Ask ask) : ask_(std::move(ask)), work_(CreateThreadpoolWork(AskOnPoolThread, this, nullptr)) {}

SdrWhiteLevel::~SdrWhiteLevel() {
    Finish();
    if (work_)
        CloseThreadpoolWork(work_);
}

float SdrWhiteLevel::NitsOf(HMONITOR monitor, uint64_t nowMs) {
    if (!monitor)
        return current_.nits;
    if (monitor != current_.monitor) {
        {
            // Also a question that still runs: back on its display, its answer would be older than the one below.
            std::lock_guard<std::mutex> lock(mutex_);
            ++selection_;
            answered_ = false;
        }
        Adopt(AskWindows(monitor));
        askedMs_ = nowMs;
        return current_.nits;
    }
    bool askAgain = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (answered_) {
            answered_ = false;
            // An answer to a question from before the game moved is of no use. No answer keeps the last one.
            if (fresh_.selection == selection_ && fresh_.known)
                Adopt(fresh_);
        }
        if (work_ && !asking_ && nowMs - askedMs_ >= kAskAgainMs) {
            askAgain = true;
            asking_ = true;
            wanted_ = monitor;
            wantedSelection_ = selection_;
        }
    }
    if (askAgain) {
        askedMs_ = nowMs;
        SubmitThreadpoolWork(work_);
    }
    return current_.nits;
}

void SdrWhiteLevel::Finish() {
    if (work_)
        WaitForThreadpoolWorkCallbacks(work_, FALSE);
}

void SdrWhiteLevel::Forget() {
    Finish();
    std::lock_guard<std::mutex> lock(mutex_);
    answered_ = false;
    current_ = {};
}

void CALLBACK SdrWhiteLevel::AskOnPoolThread(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
    auto* self = static_cast<SdrWhiteLevel*>(context);
    HMONITOR monitor = nullptr;
    uint64_t selection = 0;
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        monitor = self->wanted_;
        selection = self->wantedSelection_;
    }
    Answer answer = self->AskWindows(monitor);
    answer.selection = selection;
    std::lock_guard<std::mutex> lock(self->mutex_);
    self->fresh_ = answer;
    self->answered_ = true;
    self->asking_ = false;
}

SdrWhiteLevel::Answer SdrWhiteLevel::AskWindows(HMONITOR monitor) const {
    Answer answer{monitor, kUnknownNits, false, 0};
    float nits = 0.0f;
    if (ask_(monitor, &nits)) {
        answer.nits = std::clamp(nits, 80.0f, 1000.0f);
        answer.known = true;
    }
    return answer;
}

void SdrWhiteLevel::Adopt(const Answer& answer) {
    if (answer.monitor != current_.monitor || answer.nits != current_.nits) {
        DLL_Log("[HDR Color] Windows SDR white level: %.1f nits%s (monitor=%p, before %.1f)", answer.nits,
                answer.known ? "" : ", a guess: Windows does not say", static_cast<void*>(answer.monitor),
                current_.nits);
    }
    current_ = answer;
}
