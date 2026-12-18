// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The output a recorded program plays on (captureengine/media/program_output.h).

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "captureengine/media/program_output.h"

namespace {

using ce::media::ChooseProgramOutput;
using ce::media::ProgramSession;

AudioConfig Program(const char* name, unsigned long processId = 0) {
    AudioConfig source;
    source.enabled = true;
    source.sourceType = AudioConfig::AppAudio;
    source.processName = name;
    source.processId = processId;
    return source;
}

const ProgramSession kOnSpeakers{"game.exe", 10, "{speakers}", true, true};
const ProgramSession kOnHeadset{"Game.exe", 10, "{headset}", false, true};
const ProgramSession kOnceOnHeadset{"game.exe", 10, "{headset}", false, false};
const ProgramSession kOnceOnSpeakers{"game.exe", 10, "{speakers}", true, false};
const ProgramSession kPlayer{"player.exe", 20, "{tv}", false, true};

}  // namespace

TEST(ProgramOutputTest, IsTheDefaultUnlessTheProgramPlaysElsewhere) {
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kPlayer}), "") << "another program's output says nothing";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kPlayer, kOnSpeakers}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kPlayer, kOnHeadset}), "{headset}");
}

TEST(ProgramOutputTest, WhereItPlaysNowCountsMoreThanWhereItOnceDid) {
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kOnceOnSpeakers, kOnHeadset}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kOnceOnHeadset, kOnSpeakers}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kOnceOnHeadset}), "{headset}") << "paused, but nowhere else";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kOnHeadset, kOnSpeakers}), "") << "on both: the default";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {kOnceOnHeadset, kOnceOnSpeakers}), "");
}

TEST(ProgramOutputTest, AProgramCanBeGivenByItsProcess) {
    EXPECT_EQ(ChooseProgramOutput(Program("", 20), {kOnSpeakers, kPlayer}), "{tv}");
    EXPECT_EQ(ChooseProgramOutput(Program("", 0), {{"", 0, "{tv}", false, true}}), "");
}

TEST(ProgramOutputTest, ReadingTheMixerNeverFailsAndOnlyTouchesPrograms) {
    // Whatever this machine has, or has not: the call returns and every entry is complete.
    for (const ProgramSession& session : ce::media::ReadProgramSessions()) {
        EXPECT_NE(session.processId, 0u);
        EXPECT_FALSE(session.outputId.empty());
    }
    AudioConfig output;
    output.enabled = true;
    output.sourceType = AudioConfig::SystemAudio;
    output.device = "TV";
    std::vector<AudioConfig> sources{output};
    ce::media::FindProgramOutputs(sources);
    EXPECT_EQ(sources[0].device, "TV");
}
