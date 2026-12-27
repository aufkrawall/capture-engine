#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>

// The brightness in nits at which Windows shows SDR white on an HDR display: what the cursor, the camera and the desktop
// of a recording are made for. The user can move that slider while a recording runs, and asking Windows takes too long
// for every frame.
//
// One thread uses it. The first question for a display waits for Windows. From then on Windows is asked again once a
// second on a pool thread, and what it says counts from the next call.
class SdrWhiteLevel {
public:
    static constexpr float kUnknownNits = 203.0f;  // while Windows does not say
    static constexpr uint64_t kAskAgainMs = 1000;

    using Ask = std::function<bool(HMONITOR monitor, float* nits)>;

    SdrWhiteLevel();
    explicit SdrWhiteLevel(Ask ask);
    ~SdrWhiteLevel();
    SdrWhiteLevel(const SdrWhiteLevel&) = delete;
    SdrWhiteLevel& operator=(const SdrWhiteLevel&) = delete;

    float NitsOf(HMONITOR monitor, uint64_t nowMs);
    // Waits for a question that is on its way.
    void Finish();
    // The next recording starts without what this one knew.
    void Forget();

private:
    struct Answer {
        HMONITOR monitor = nullptr;
        float nits = kUnknownNits;
        bool known = false;
        uint64_t selection = 0;  // selection_ when Windows was asked on the pool thread
    };

    static void CALLBACK AskOnPoolThread(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK);
    Answer AskWindows(HMONITOR monitor) const;
    void Adopt(const Answer& answer);

    Ask ask_;
    PTP_WORK work_ = nullptr;
    Answer current_;
    uint64_t askedMs_ = 0;

    std::mutex mutex_;  // guards the ones below, shared with the pool thread
    uint64_t selection_ = 0;  // counts the changes of display; a question from before one is not answered any more
    HMONITOR wanted_ = nullptr;
    uint64_t wantedSelection_ = 0;
    bool asking_ = false;
    bool answered_ = false;
    Answer fresh_;
};
