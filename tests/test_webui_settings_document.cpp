// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The layout document as the server parses it: what a broken one costs, and how the packed bundle is searched for it
// (llm-wiki/webui.md). The shipped document's own content - every key has one home, every enum value has words - is
// tests/test_webui_settings_layout.cpp, so the parser is tested without the whole settings surface.
#include "frontend/webui/webui_layout.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "source_fragment_reader.h"
#include "tests/webui_fakes.h"

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::LoadSettingsLayout;
using ce::frontend::webui::SettingsLayout;
using ce::frontend::webui::testing::PackBundleForTest;

constexpr const char* kLayoutPath = "frontend/webui/assets/layout/settings_layout.json";

}  // namespace

// The loader refuses what it cannot render, and says where. Each case is one mistake a person actually makes.
TEST(SettingsLayoutDocument, RefusesADocumentItCannotRender) {
    const std::string good = R"({"version":1,"pages":[{"id":"recording","label":"Recording",
        "icon":"recording","tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps","min":"0","max":"10","step":"0.01"}]}]}]}]})";
    SettingsLayout layout;
    std::string error;
    ASSERT_TRUE(layout.Parse(good, error)) << error;
    EXPECT_EQ(1u, layout.row_count());
    ASSERT_NE(nullptr, layout.FindRow("video.FPS")) << "a lookup is case-insensitive";
    EXPECT_EQ("0", layout.FindRow("video.FPS")->min);
    EXPECT_EQ("10", layout.FindRow("video.FPS")->max);
    EXPECT_EQ("0.01", layout.FindRow("video.FPS")->step);

    auto one_row = [](const std::string& key, const std::string& widget, const std::string& extra) {
        return R"({"pages":[{"id":"recording","label":"Recording","icon":"recording","tabs":[{"id":"c","label":"C","cards":[{"id":"v","title":"V",)"
               R"("rows":[{"key":")" + key + R"(","tier":"basic","widget":")" + widget + R"(","label":"L","help":"H.",)" + extra + R"(}]}]}]}]})";
    };
    EXPECT_FALSE(layout.Parse(one_row("Video.fps", "number", R"("step":"0")"), error));
    EXPECT_NE(std::string::npos, error.find("step")) << error;
    EXPECT_FALSE(layout.Parse(one_row("Video.fps", "number", R"("min":"abc")"), error));
    EXPECT_NE(std::string::npos, error.find("min")) << error;
    EXPECT_FALSE(layout.Parse(one_row("Video.encoder", "text", R"("step":"0.1")"), error));
    EXPECT_NE(std::string::npos, error.find("step")) << error;
    // The same row twice: a person would edit one and wonder why nothing happened.
    const std::string duplicated = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"},
        {"key":"Video.FPS","tier":"expert","widget":"number","label":"Rate","help":"Again."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(duplicated, error));
    EXPECT_NE(std::string::npos, error.find("twice")) << error;
    // A widget the editor has no control for.
    const std::string unknown_widget = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"dial","label":"Frame rate","help":"Rate."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(unknown_widget, error));
    EXPECT_NE(std::string::npos, error.find("widget")) << error;
    // A select whose values would show as stored spellings.
    const std::string unlabelled = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.rate_control","tier":"basic","widget":"select","label":"Rate control",
        "help":"How the encoder spends bits."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(unlabelled, error));
    EXPECT_NE(std::string::npos, error.find("value_labels")) << error;
    // Only a number can stand for "off" with its zero.
    const std::string switched_text = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.encoder","tier":"basic","widget":"text","label":"Encoder","help":"The encoder.",
        "switch_key":"Video.enabled"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(switched_text, error));
    EXPECT_NE(std::string::npos, error.find("switch")) << error;

    // A hidden key with no reason is a silent omission.
    const std::string unexplained = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","label":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"}]}]}]}],
        "hidden":[{"key":"UI.first_run_done","reason":"Short."}]})";
    EXPECT_FALSE(layout.Parse(unexplained, error));
    EXPECT_NE(std::string::npos, error.find("reason")) << error;

    // A member nobody reads is a typo, not a feature.
    const std::string misspelled = R"({"pages":[{"id":"recording","label":"Recording","icon":"recording",
        "tabs":[{"id":"capture","label":"Capture","cards":[{"id":"video","title":"Video",
        "rows":[{"key":"Video.fps","tier":"basic","widget":"number","lable":"Frame rate",
        "help":"The rate the file is written at.","unit":"fps"}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(misspelled, error));
    EXPECT_NE(std::string::npos, error.find("unknown member")) << error;

    // A card that neither names keys nor says the page builds it.
    const std::string empty_card = R"({"pages":[{"id":"settings","label":"Settings","icon":"settings",
        "tabs":[{"id":"look","label":"Appearance","cards":[{"id":"look","title":"Theme","rows":[]}]}]}]})";
    EXPECT_FALSE(layout.Parse(empty_card, error));
    EXPECT_NE(std::string::npos, error.find("source")) << error;

    // A card the page builds itself may not also name keys.
    const std::string source_with_rows = R"({"pages":[{"id":"settings","label":"Settings","icon":"settings",
        "tabs":[{"id":"look","label":"Appearance","cards":[{"id":"look","title":"Theme","source":"prefs",
        "rows":[{"key":"UI.open_on_launch","tier":"basic","widget":"toggle","label":"Open on launch",
        "help":"Opens the window when CaptureEngine starts."}]}]}]}]})";
    EXPECT_FALSE(layout.Parse(source_with_rows, error));
    EXPECT_NE(std::string::npos, error.find("names no keys")) << error;

    // A word a codec does not have: the sentence says what is written instead, and the word itself has to be one the
    // row offers - otherwise the page hides nothing and the sentence names a value nobody can pick.
    const std::string labels = R"("value_labels":{"default":"Automatic","16":"16-bit","32":"32-bit"})";
    auto withholding = [&](const std::string& depends_on) {
        return one_row("Audio.bit_depth", "select", labels + R"(,"depends_on":)" + depends_on);
    };
    ASSERT_TRUE(layout.Parse(withholding(R"({"key":"Audio.codec","values":["alac","flac"],
        "omit":{"flac":{"32":"FLAC writes these at 32-bit."}}})"), error)) << error;
    EXPECT_NE(nullptr, layout.FindRow("Audio.bit_depth")->Omitted("flac", "32"));
    // A condition value the row does not list, a word it has no label for, a word with no sentence, and a row with no
    // list at all: every one of them is a document that would mislead.
    EXPECT_FALSE(layout.Parse(withholding(R"({"key":"Audio.codec","values":["alac"],
        "omit":{"wavpack":{"32":"WavPack is no codec of this page."}}})"), error));
    EXPECT_NE(std::string::npos, error.find("no value of the condition")) << error;
    EXPECT_FALSE(layout.Parse(withholding(R"({"key":"Audio.codec","values":["alac"],
        "omit":{"alac":{"24":"ALAC writes 24-bit."}}})"), error));
    EXPECT_NE(std::string::npos, error.find("24")) << error;
    EXPECT_FALSE(layout.Parse(withholding(R"({"key":"Audio.codec","values":["flac"],
        "omit":{"flac":{"32":""}}})"), error));
    EXPECT_NE(std::string::npos, error.find("sentence")) << error;
    EXPECT_FALSE(layout.Parse(one_row("Audio.bit_depth", "number", R"("depends_on":{"key":"Audio.codec",
        "values":["alac"],"omit":{"alac":{"32":"ALAC writes 24-bit."}}})"), error));
    EXPECT_NE(std::string::npos, error.find("only a select")) << error;

    // What some encoders cannot do: a rule that could never apply, or a warning without its sentence, is a mistake.
    auto limited = [&](const std::string& widget, const std::string& rule) {
        return one_row("Audio.bit_depth", widget, labels + R"(,"encoder_limits":[{)" + rule + "}]");
    };
    ASSERT_TRUE(layout.Parse(limited("segmented", R"("encoders":["mf","h264","av1_amf"],"values":["32"],
        "while":{"key":"Video.rate_control","values":["CQ"]})"), error)) << error;
    EXPECT_EQ("Video.rate_control", layout.FindRow("Audio.bit_depth")->encoder_limits.at(0).while_key);
    ASSERT_TRUE(layout.Parse(limited("select", R"("encoders":["mf"])"), error)) << error;
    for (const char* unknown : {"x264", "h264_", "_amf", "amf_h264", "h264_amf_"}) {
        EXPECT_FALSE(layout.Parse(limited("select", R"("encoders":[")" + std::string(unknown) + R"("])"), error));
        EXPECT_NE(std::string::npos, error.find("unknown encoder")) << unknown << ": " << error;
    }
    EXPECT_FALSE(layout.Parse(limited("select", R"("encoders":["mf"],"values":["24"])"), error));
    EXPECT_NE(std::string::npos, error.find("no label for")) << error;
    EXPECT_FALSE(layout.Parse(limited("select", R"("encoders":["mf"],"advised":["16"])"), error));
    EXPECT_NE(std::string::npos, error.find("when the word fails")) << error;
    EXPECT_FALSE(layout.Parse(limited("ladder", R"("encoders":["mf"])"), error));
    EXPECT_NE(std::string::npos, error.find("select or segmented")) << error;
}

// The shipped bundle stores the layout content-hashed ("layout/settings_layout.9f3c....json"), so the server finds it
// by the name's stem and never has to know the hash the packer chose.
TEST(SettingsLayoutDocument, FindsTheLayoutInThePackedBundleByItsStem) {
    const std::string text = ce::test_source::ReadFile(std::filesystem::current_path() / kLayoutPath);
    ASSERT_FALSE(text.empty()) << kLayoutPath;
    AssetBundle bundle;
    std::string error;
    ASSERT_TRUE(bundle.Parse(PackBundleForTest({{"layout/settings_layout.9f3c1a5d.json", text},
                                               {"index.html", "<!DOCTYPE html>"}}),
                             error)) << error;
    SettingsLayout layout;
    ASSERT_TRUE(LoadSettingsLayout(bundle, layout, error)) << error;
    EXPECT_GT(layout.row_count(), 200u);
    EXPECT_NE(nullptr, layout.FindRow("Video.fps"));
    ASSERT_NE(nullptr, layout.FindRow("Graphics.sharpen_contrast"));
    EXPECT_EQ("0.1", layout.FindRow("Graphics.sharpen_contrast")->step);
    ASSERT_NE(nullptr, layout.FindRow("UE5.tonemapper_sharpen"));
    EXPECT_EQ("0.01", layout.FindRow("UE5.tonemapper_sharpen")->step);
    EXPECT_NE(nullptr, layout.FindHidden("UI.first_run_done"));

    // A bundle without the document is an error with a sentence, not an empty layout the page would render blank.
    AssetBundle empty;
    ASSERT_TRUE(empty.Parse(PackBundleForTest({{"index.html", "<!DOCTYPE html>"}}), error)) << error;
    SettingsLayout missing;
    EXPECT_FALSE(LoadSettingsLayout(empty, missing, error));
    EXPECT_NE(std::string::npos, error.find("settings_layout")) << error;
    EXPECT_TRUE(missing.empty());
}

// Two copies of the layout in one bundle would let the server validate a document the page never fetches, so the
// loader refuses the ambiguity instead of taking the first entry.
TEST(SettingsLayoutDocument, RefusesTwoCopiesOfTheLayoutInOneBundle) {
    const std::string text = ce::test_source::ReadFile(std::filesystem::current_path() / kLayoutPath);
    ASSERT_FALSE(text.empty()) << kLayoutPath;
    AssetBundle bundle;
    std::string error;
    ASSERT_TRUE(bundle.Parse(PackBundleForTest({{"layout/settings_layout.11111111.json", text},
                                               {"layout/settings_layout.22222222.json", text},
                                               {"index.html", "<!DOCTYPE html>"}}),
                            error))
        << error;
    SettingsLayout layout;
    EXPECT_FALSE(LoadSettingsLayout(bundle, layout, error));
    EXPECT_NE(std::string::npos, error.find("11111111")) << error;
    EXPECT_NE(std::string::npos, error.find("22222222")) << error;
    EXPECT_TRUE(layout.empty());
}
