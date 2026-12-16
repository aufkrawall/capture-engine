#pragma once

#include <windows.h>
#include <cstdint>

namespace ce::fg_session {

struct FGSessionSnapshot;
struct FGActionPlan;

// The exact native chain that received an authoritative Streamline handoff.
// PCL markers describe title activity, while the output clock starts when CE
// is actually called for that chain's first Streamline output.
struct StreamlineStartupOutput {
    void* swapchain = nullptr;
    uint64_t handoff = 0;
    int64_t enteredUs = 0;
};
void RecordStreamlineStartupHandoff(void* swapchain, int64_t timeUs);
void RecordStreamlineStartupTitlePresent(uint32_t frameId, int64_t timeUs);
void RecordStreamlineStartupNativePresent(void* swapchain, const char* method);
StreamlineStartupOutput BeginStreamlineStartupOutput(void* swapchain);
void EndStreamlineStartupOutput(const StreamlineStartupOutput& output);

// The trace stores state changes and callback arrival edges. Its exit writer
// reads only published data and skips any slot interrupted during publication.
void RecordPublishedFGState(const FGSessionSnapshot& snapshot, const FGActionPlan& plan);
void RecordFFXContextCreate(void* context, uint32_t effectId, uint32_t status, bool isSwapchain);
void RecordFFXContextDestroy(void* context, uint32_t effectId, uint32_t status, bool isSwapchain);
void RecordFFXConfigure(void* context, bool enabled, void* originalCallback, void* bridgeKey, uint32_t status);
void RecordFFXCallbackArrival(void* userCtx, uint64_t frameId, bool isGenerated, bool bridgeValid);
void RecordStreamlineDLSSGOptions(uint32_t viewport, bool enabled, uint32_t status);
void RecordStreamlineFeatureLifecycle(const char* api, uint32_t argument, uint32_t status);
void RecordStreamlineReflexOptions(uint32_t mode, uint32_t status);
void RecordStreamlineReflexSleepFailure(uint32_t status);
void RecordSwapchainTransition(const char* action, void* swapchain, void* device, void* queue, uint32_t status);

// The buffer types one slSetTag/slSetTagForFrame call handed to Streamline, split by whether the tag carried a
// native resource. DLSS-G reads them later on its own thread, where a role that was never supplied is a null read
// no log line precedes (Alan Wake 2, sessions dargo4/dargo5).
class StreamlineTagRoles {
   public:
    static constexpr uint32_t kTrackedTypes = 128;

    void Add(uint32_t type, bool hasResource) {
        if (type >= kTrackedTypes) {
            ++untracked_;
            return;
        }
        (hasResource ? supplied_ : empty_)[type / 64] |= uint64_t{1} << (type % 64);
    }
    bool Supplied(uint32_t type) const { return Contains(supplied_, type); }
    bool Empty(uint32_t type) const { return Contains(empty_, type); }
    uint32_t Untracked() const { return untracked_; }

   private:
    static bool Contains(const uint64_t (&set)[2], uint32_t type) {
        return type < kTrackedTypes && ((set[type / 64] >> (type % 64)) & 1) != 0;
    }

    uint64_t supplied_[2] = {};
    uint64_t empty_[2] = {};
    uint32_t untracked_ = 0;
};
// Keeps the most recent calls only; nothing is logged until the exit writer prints them.
void RecordStreamlineTagCall(uint32_t viewport, const void* frameToken, const StreamlineTagRoles& roles);

bool WriteTransitionHistoryFile(const char* sessionDir, const char* triggerReason, DWORD exitCode);

}  // namespace ce::fg_session
