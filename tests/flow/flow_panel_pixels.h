#pragma once

// The overlay panel as the FidelityFX runtime's outputs show it (fakes/output_pixel_probe.h), judged per phase of a
// scenario: there on every output, blended once, its text and graph moving.

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "tests/flow/fakes/output_pixel_probe.h"
#include "tests/flow/flow_host.h"
#include "tests/flow/graph_motion_oracle.h"

namespace ce::flow {

using ce::flow::fake::OutputPanelObservation;

// The panel's pixels are judged here: it is drawn at 150% with CE's default font in a 640x360 frame, where the graph
// moves ~2.7 px per output and clears the Present-chain stand-in's 16 px corner. The history point lies inside the
// game's HUD element in the frame's bottom-right corner (fsrTestHudWindow, flow_host_fidelityfx.cpp), the region over
// the panel's side of the frame.
inline constexpr UINT kPixelFrameWidth = 640;
inline constexpr UINT kPixelFrameHeight = 360;
inline constexpr UINT kHudPointX = kPixelFrameWidth - 10;
inline constexpr UINT kHudPointY = kPixelFrameHeight - 10;
inline constexpr UINT kPanelRegion[4] = {15, 15, 450, 340};

inline void UsePixelOracleGeometry(GameOptions& options) {
    options.width = kPixelFrameWidth;
    options.height = kPixelFrameHeight;
    options.overlayDpiScale = 1.5f;
    options.overlayScalePercent = 100;
    options.fullPostProcess = true;  // the scene and HUD thresholds are those of the corrected image
}

struct PixelOracleReader {
    std::function<uint64_t(uint64_t, OutputPanelObservation*)> readObs;

    std::vector<OutputPanelObservation> Collect(uint64_t begin, uint64_t end) const {
        std::vector<OutputPanelObservation> out;
        for (uint64_t i = begin; i < end; ++i) {
            OutputPanelObservation obs{};
            const uint64_t total = readObs(i, &obs);
            EXPECT_GE(total, end);
            out.push_back(obs);
        }
        return out;
    }
};

// The graph's motion between consecutive outputs of a phase (graph_motion_oracle.h).
inline std::vector<graph_motion::Shift> GraphSteps(const std::vector<OutputPanelObservation>& frames) {
    std::vector<graph_motion::Shift> steps;
    for (size_t i = 1; i < frames.size(); ++i)
        steps.push_back(graph_motion::EstimateShift(frames[i - 1].graphProfile, frames[i].graphProfile,
                                                    fake::kGraphProfileColumns, 16));
    return steps;
}

// `handoverOutputs`: an enable begins with the UI baseline drawing the overlay once per game frame, onto the copy of
// the UI resource AMD composes into both of that frame's outputs, until the final-batch route proved itself and draws
// each output (make before break, ffx_output_frames.h). Within that many outputs, two outputs of one game frame may show
// the same graph; nowhere else.
inline void VerifyPhasePixels(const char* phaseName, const std::vector<OutputPanelObservation>& frames, bool expectHud,
                       bool checkTextChanges, bool checkGraphMotion, size_t handoverOutputs = 0) {
    SCOPED_TRACE(phaseName);
    ASSERT_FALSE(frames.empty());
    std::set<uint64_t> textHashes;
    for (size_t i = 0; i < frames.size(); ++i) {
        const auto& obs = frames[i];
        SCOPED_TRACE(i);
        ASSERT_EQ(obs.hasPanel, 1u) << "missing overlay panel on frame " << obs.frame << " corner=0x" << std::hex
                                    << obs.sceneCorner << " bg=0x" << obs.bgPixel << std::dec;
        ASSERT_GE(obs.panelWidth, 160u) << "collapsed panel width on frame " << obs.frame;
        ASSERT_GE(obs.panelHeight, 55u) << "collapsed panel height on frame " << obs.frame;
        ASSERT_EQ(obs.bgDoubleBlended, 0u)
            << "double-blended panel alpha on frame " << obs.frame << " bg=0x" << std::hex << obs.bgPixel
            << " corner=0x" << obs.sceneCorner << std::dec;
        if (expectHud)
            ASSERT_GE(obs.refPixel & 255u, 125u) << "missing game HUD on frame " << obs.frame;
        else
            ASSERT_LT(obs.refPixel & 255u, 55u) << "stale game HUD on frame " << obs.frame;
        textHashes.insert(obs.textHash);
    }
    if (checkTextChanges)
        EXPECT_GE(textHashes.size(), 2u) << phaseName << " froze the overlay text across update intervals";
    if (!checkGraphMotion)
        return;
    auto steps = GraphSteps(frames);
    size_t sharedBaselineOutputs = 0;
    for (size_t i = 0; i < steps.size() && i < handoverOutputs; ++i) {
        if (frames[i].frame == frames[i + 1].frame && steps[i].measured && steps[i].pixels < 0.25) {
            steps[i].measured = false;
            ++sharedBaselineOutputs;
        }
    }
    EXPECT_LE(sharedBaselineOutputs, handoverOutputs / 2) << phaseName;
    EXPECT_GT(frames.back().graphColumns, 100u) << phaseName << ": no frame-time graph";
    const auto verdict = graph_motion::JudgeSteps(steps, {}, 0.35);
    // A step is measurable once a frame-time spike is in view (a flat line matches itself at every shift); from then
    // on nearly every step must be.
    const auto firstMeasured = std::find_if(steps.begin(), steps.end(), [](const auto& step) { return step.measured; });
    const size_t inView = static_cast<size_t>(steps.end() - firstMeasured);
    EXPECT_GE(verdict.measured, (std::max)(size_t{30}, inView * 9 / 10))
        << phaseName << ": graph motion measurable on too few of " << inView << " outputs with a spike in view";
    // A rescale redraws every column; one per text update at most, never a steady state.
    EXPECT_LE(verdict.rescaled, steps.size() / 20 + 2) << phaseName << ": graph redrawn instead of scrolled";
    EXPECT_EQ(verdict.backwards + verdict.holds + verdict.jumps, 0u)
        << phaseName << ": uneven graph motion (" << verdict.holds << " holds, " << verdict.jumps << " jumps, "
        << verdict.backwards << " backwards of " << verdict.measured << " measured, median "
        << verdict.medianPixels << " px); first " << verdict.firstViolation << "; steps " << [&] {
               std::string list;
               for (size_t index : verdict.violations)
                   list += std::to_string(index) + "(f" + std::to_string(frames[index + 1].frame) + ") ";
               return list;
           }();
}

}  // namespace ce::flow
