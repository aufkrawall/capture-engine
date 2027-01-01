#pragma once

#include <cstdint>

#include "hook/pacing/fps_limiter_policy.h"

// Limiter entry of a recursion-guarded Direct3D 9 / Direct3D 8 Present hook: one
// call per application Present, made after the real Present returned.
//
// Those hooks used to take Apply()'s default site, whose 2 ms duplicate window
// passes a second entry unpaced. They have no second entry (nested Present,
// PresentEx and swap-chain Present calls return before the limiter), so the
// window could only hit real frames: one that blocks in a V-Synced Present is
// followed by one whose Present returns at once, less than 2 ms after the last
// release. BioShock under -dx9 with a 140 cap and 144 Hz V-Sync presented
// 144.0 fps, with 4-8 of 120 frames skipped (session 20270101_013320).
//
// What can pace one of these frames twice is a layered runtime, and that is a
// structural fact: a wrapper (d3d8to9, D3D9On12) that presents through another
// API CE hooks has already been through the limiter when the outer Present
// returns on the same thread.
namespace ce::application_present_pacing {

// Apply() calls made on this thread, counted by FpsLimiter::Apply itself.
inline thread_local uint32_t t_limiterApplies = 0;

inline void NoteLimiterApply() {
    ++t_limiterApplies;
}

// `runtimePresentsElsewhere`: the runtime hands the frame to another hooked API,
// possibly on a thread of its own, so this entry cannot claim the frame alone.
inline fps_limiter_policy::PresentSite ResolveSite(bool runtimePresentsElsewhere) {
    return runtimePresentsElsewhere ? fps_limiter_policy::PresentSite::kDuplicateProne
                                    : fps_limiter_policy::PresentSite::kUniqueApplicationPresent;
}

// Begin() when the outermost Present hook is entered, Pace() once after the real
// Present returned, both on the presenting thread.
class PresentPacing {
public:
    void Begin() {
        appliesAtBegin_ = t_limiterApplies;
    }

    // False when the submission failed or a nested Present already paced this frame. A failed
    // submission never enters the limiter, so an immediate retry keeps its original cadence slot.
    template <typename Limiter>
    bool Pace(Limiter& limiter, bool runtimePresentsElsewhere, bool presentationSucceeded = true) const {
        if (!presentationSucceeded || t_limiterApplies != appliesAtBegin_) {
            return false;
        }
        limiter.Apply(false, ResolveSite(runtimePresentsElsewhere));
        return true;
    }

private:
    uint32_t appliesAtBegin_ = 0;
};

}  // namespace ce::application_present_pacing
