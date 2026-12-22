// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The output a recorded program plays on (captureengine/media/program_output.h).

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "captureengine/media/program_output.h"
#include "common/platform/process_parent.h"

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

ProgramSession OnSpeakers() {
    return {"game.exe", 10, "{speakers}", true, true};
}
ProgramSession OnHeadset() {
    return {"Game.exe", 10, "{headset}", false, true};
}
ProgramSession OnceOnHeadset() {
    return {"game.exe", 10, "{headset}", false, false};
}
ProgramSession OnceOnSpeakers() {
    return {"game.exe", 10, "{speakers}", true, false};
}
ProgramSession Player() {
    return {"player.exe", 20, "{tv}", false, true};
}

}  // namespace

TEST(ProgramOutputTest, IsTheDefaultUnlessTheProgramPlaysElsewhere) {
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {Player()}), "") << "another program's output says nothing";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {Player(), OnSpeakers()}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {Player(), OnHeadset()}), "{headset}");
}

TEST(ProgramOutputTest, WhereItPlaysNowCountsMoreThanWhereItOnceDid) {
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {OnceOnSpeakers(), OnHeadset()}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {OnceOnHeadset(), OnSpeakers()}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {OnceOnHeadset()}), "{headset}") << "paused, but nowhere else";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {OnHeadset(), OnSpeakers()}), "") << "on both: the default";
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {OnceOnHeadset(), OnceOnSpeakers()}), "");
}

TEST(ProgramOutputTest, AProgramCanBeGivenByItsProcess) {
    EXPECT_EQ(ChooseProgramOutput(Program("", 20), {OnSpeakers(), Player()}), "{tv}");
    EXPECT_EQ(ChooseProgramOutput(Program("", 0), {{"", 0, "{tv}", false, true}}), "");
}

// `process=` also takes a path or the end of one, and a game added with "Match full path" is written that way.
TEST(ProgramOutputTest, AProgramCanBeGivenByItsPath) {
    ProgramSession session = OnHeadset();
    session.path = "C:\\Games\\Sammlung \xC3\x9C\\Game\\Game.exe";
    for (const char* selector : {"C:\\Games\\Sammlung \xC3\x9C\\Game\\game.exe", "c:/games/sammlung \xC3\xBC/game/GAME.EXE",
                                 "Game\\game.exe", "\\Game\\game.exe", "game.exe"})
        EXPECT_EQ(ChooseProgramOutput(Program(selector), {OnceOnSpeakers(), session}), "{headset}") << selector;
    for (const char* selector : {"C:\\Other\\Game\\game.exe", "ame\\game.exe", "Game\\other.exe", "Game\\"})
        EXPECT_EQ(ChooseProgramOutput(Program(selector), {session}), "") << selector;
    EXPECT_EQ(ChooseProgramOutput(Program("Game\\game.exe"), {OnHeadset()}), "") << "Windows does not say where it is from";
}

// The capture of a program hears the processes it started, whatever they are called.
TEST(ProgramOutputTest, AProgramPlaysWhereTheProcessesItStartedPlay) {
    ProgramSession session{"render.exe", 30, "{headset}", false, true, "C:\\Game\\bin\\render.exe"};
    session.startedBy = {{20, "game.exe", "C:\\Game\\game.exe"}, {10, "launcher.exe", "C:\\Launcher\\launcher.exe"}};
    EXPECT_EQ(ChooseProgramOutput(Program("game.exe"), {session}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("Game\\game.exe"), {session}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("launcher.exe"), {session}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("", 20), {session}), "{headset}");
    EXPECT_EQ(ChooseProgramOutput(Program("other.exe"), {session}), "");
    EXPECT_EQ(ChooseProgramOutput(Program("", 40), {session}), "");
}

TEST(ProgramOutputTest, AProcessIsReadWithThoseThatStartedIt) {
    const auto line = ce::platform::ReadProgramLine(GetCurrentProcessId());
    ASSERT_FALSE(line.empty());
    EXPECT_EQ(line[0].processId, GetCurrentProcessId());
    EXPECT_EQ(line[0].name, "unit_tests.exe");
    EXPECT_TRUE(line[0].path.ends_with("\\unit_tests.exe")) << line[0].path;
    if (line.size() > 1) {  // whoever started the tests may have ended
        DWORD parent = 0;
        ASSERT_TRUE(ce::process_parent::QueryParentProcessId(GetCurrentProcess(), &parent));
        EXPECT_EQ(line[1].processId, parent);
    }
    EXPECT_TRUE(ce::platform::ReadProgramLine(0).empty());
}

TEST(ProgramOutputTest, ReadingTheMixerNeverFailsAndOnlyTouchesPrograms) {
    // Whatever this machine has, or has not: the call returns and every entry is complete.
    for (const ProgramSession& session : ce::platform::ReadProgramSessions()) {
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
