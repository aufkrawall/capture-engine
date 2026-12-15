// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The web UI's preferences file (frontend/webui/webui_prefs_file.cpp): a missing file is the first run, a failure is
// logged once per distinct cause with its repeats counted, and the first success after one says so (plan section 11
// "prefs read/write failure"). Each test works in its own directory under the temp folder.
#include "frontend/webui/webui_prefs_file.h"
#include "frontend/webui/webui_prefs.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using ce::frontend::webui::MakeFilePreferencesStore;
using ce::frontend::webui::UiPreferences;

class WebUiPreferencesFile : public ::testing::Test {
protected:
    void SetUp() override {
        const ::testing::TestInfo* info = ::testing::UnitTest::GetInstance()->current_test_info();
        directory_ = std::filesystem::temp_directory_path() /
                     ("ce_webui_prefs_" + std::to_string(GetCurrentProcessId()) + "_" + info->name());
        std::filesystem::remove_all(directory_);
        std::filesystem::create_directories(directory_);
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(directory_, ignored);
    }

    std::string Directory() const { return directory_.string(); }
    std::filesystem::path File() const { return directory_ / "webui_prefs.json"; }
    void Write(const std::string& text) const { std::ofstream(File(), std::ios::binary) << text; }
    ce::frontend::webui::PreferencesLog Sink() {
        return [this](int32_t, const std::string& line) { log_.push_back(line); };
    }
    size_t Lines(const std::string& text) const {
        size_t count = 0;
        for (const std::string& line : log_)
            count += line.find(text) != std::string::npos ? 1 : 0;
        return count;
    }

    std::filesystem::path directory_;
    std::vector<std::string> log_;
};

TEST_F(WebUiPreferencesFile, AMissingFileIsTheFirstRunAndASavedOneReadsBack) {
    auto store = MakeFilePreferencesStore(Directory(), Sink());
    UiPreferences prefs;
    EXPECT_FALSE(store->Load(prefs));
    EXPECT_EQ(prefs.theme, "system");
    EXPECT_TRUE(log_.empty()) << "no file yet is not a failure";
    prefs.theme = "dark";
    ASSERT_TRUE(store->Save(prefs));
    UiPreferences read_back;
    ASSERT_TRUE(store->Load(read_back));
    EXPECT_EQ(read_back.theme, "dark");
    EXPECT_TRUE(log_.empty());
}

TEST_F(WebUiPreferencesFile, AnInvalidFileIsLoggedOnceUntilItIsReadableAgain) {
    Write("{\"theme\": \"plaid\"}");
    auto store = MakeFilePreferencesStore(Directory(), Sink());
    UiPreferences prefs;
    for (int attempt = 0; attempt < 3; ++attempt)
        EXPECT_FALSE(store->Load(prefs));
    EXPECT_EQ(prefs.theme, "system") << "the page shows the defaults";
    EXPECT_EQ(Lines("[WebUI] prefs read failed (not a valid preferences document)"), 1u);
    prefs.theme = "light";
    ASSERT_TRUE(store->Save(prefs));
    ASSERT_TRUE(store->Load(prefs));
    EXPECT_EQ(Lines("[WebUI] prefs read works again (+2 unchanged)"), 1u);
}

// The settings pages' detail level ("Advanced" in the top bar) is stored like the theme: it survives the next launch's
// new origin, a single-key PUT leaves it alone, and a hand-edited spelling outside its two values falls back to basic.
TEST_F(WebUiPreferencesFile, TheSettingsDetailIsStoredAndAnUnknownOneFallsBackToBasic) {
    using ce::frontend::webui::MergeUiPreferences;
    using ce::frontend::webui::ParseUiPreferences;
    using ce::frontend::webui::SerializeUiPreferences;
    UiPreferences prefs;
    EXPECT_EQ(prefs.settings_detail, "basic") << "a first run shows the everyday rows";
    bool valid = false;
    ASSERT_TRUE(MergeUiPreferences(R"({"settingsDetail":"advanced"})", prefs, valid));
    EXPECT_TRUE(valid);
    EXPECT_EQ(prefs.settings_detail, "advanced");
    ASSERT_TRUE(MergeUiPreferences(R"({"theme":"dark"})", prefs, valid));
    EXPECT_EQ(prefs.settings_detail, "advanced") << "a PUT of another field keeps it";

    auto store = MakeFilePreferencesStore(Directory(), Sink());
    ASSERT_TRUE(store->Save(prefs));
    UiPreferences read_back;
    ASSERT_TRUE(store->Load(read_back));
    EXPECT_EQ(read_back.settings_detail, "advanced");
    EXPECT_NE(SerializeUiPreferences(read_back).find(R"("settingsDetail":"advanced")"), std::string::npos);

    UiPreferences edited;
    EXPECT_TRUE(ParseUiPreferences(R"({"settingsDetail":"everything"})", edited, valid));
    EXPECT_FALSE(valid) << "the caller logs a value it does not know";
    EXPECT_EQ(edited.settings_detail, "basic");
}

TEST_F(WebUiPreferencesFile, TheThumbnailChoiceIsStoredAndAnUnknownOneShowsAll) {
    using ce::frontend::webui::MergeUiPreferences;
    using ce::frontend::webui::ParseUiPreferences;
    UiPreferences prefs;
    EXPECT_EQ(prefs.thumbnails, "all");
    bool valid = false;
    ASSERT_TRUE(MergeUiPreferences(R"({"thumbnails":"local"})", prefs, valid));
    EXPECT_TRUE(valid);
    auto store = MakeFilePreferencesStore(Directory(), Sink());
    ASSERT_TRUE(store->Save(prefs));
    UiPreferences read_back;
    ASSERT_TRUE(store->Load(read_back));
    EXPECT_EQ(read_back.thumbnails, "local");
    UiPreferences edited;
    EXPECT_TRUE(ParseUiPreferences(R"({"thumbnails":"network"})", edited, valid));
    EXPECT_FALSE(valid);
    EXPECT_EQ(edited.thumbnails, "all");
}

TEST_F(WebUiPreferencesFile, TheGamesPagesListAndItsOrdersAreStored) {
    using ce::frontend::webui::MergeUiPreferences;
    UiPreferences prefs;
    bool valid = false;
    ASSERT_TRUE(MergeUiPreferences(R"({"gamesView":"find","gamesSort":"capture","findSort":"new"})", prefs, valid));
    EXPECT_TRUE(valid);
    auto store = MakeFilePreferencesStore(Directory(), Sink());
    ASSERT_TRUE(store->Save(prefs));
    UiPreferences read_back;
    ASSERT_TRUE(store->Load(read_back));
    EXPECT_EQ(read_back.games_view, "find");
    EXPECT_EQ(read_back.games_sort, "capture");
    EXPECT_EQ(read_back.find_sort, "new");
    ASSERT_TRUE(MergeUiPreferences(R"({"gamesSort":"size"})", read_back, valid));
    EXPECT_FALSE(valid) << "an unknown order is refused";
    EXPECT_EQ(read_back.games_sort, "capture") << "and the stored one stays";
}

// A folder the store cannot write to (here: a file where the folder should be) fails every save the same way: one
// line names the step and the Win32 error, and the repeats are not logged one by one.
TEST_F(WebUiPreferencesFile, AFailingSaveIsLoggedOnceWithItsStepAndError) {
    const std::filesystem::path blocker = directory_ / "not_a_folder";
    std::ofstream(blocker) << "x";
    auto store = MakeFilePreferencesStore(blocker.string(), Sink());
    UiPreferences prefs;
    EXPECT_FALSE(store->Save(prefs));
    EXPECT_FALSE(store->Save(prefs));
    ASSERT_EQ(Lines("[WebUI] prefs write failed (create, error "), 1u) << (log_.empty() ? "" : log_.front());
    EXPECT_EQ(log_.size(), 1u);
}

TEST_F(WebUiPreferencesFile, PickerFoldersPersistOnDiskWithoutExposingThemToTheBrowser) {
    using ce::frontend::webui::MergeUiPreferences;
    using ce::frontend::webui::SerializeUiPreferences;
    auto store = MakeFilePreferencesStore(Directory(), Sink());
    ASSERT_TRUE(store->Update([](UiPreferences& prefs) {
        prefs.theme = "dark";
        prefs.last_folder_dir = "D:\\Captures";
        prefs.last_program_dir = "C:\\Games\\Cyberpunk";
        prefs.last_dll_dir = "E:\\Tools\\DLSS";
        return true;
    }));

    UiPreferences read_back;
    ASSERT_TRUE(store->Load(read_back));
    EXPECT_EQ(read_back.theme, "dark");
    EXPECT_EQ(read_back.last_folder_dir, "D:\\Captures");
    EXPECT_EQ(read_back.last_program_dir, "C:\\Games\\Cyberpunk");
    EXPECT_EQ(read_back.last_dll_dir, "E:\\Tools\\DLSS");

    // Browser-facing serialization never exposes local paths.
    const std::string browser_json = SerializeUiPreferences(read_back);
    EXPECT_EQ(browser_json.find("lastDllDir"), std::string::npos);
    EXPECT_EQ(browser_json.find("lastProgramDir"), std::string::npos);
    EXPECT_EQ(browser_json.find("lastFolderDir"), std::string::npos);
    EXPECT_EQ(browser_json.find("E:\\\\Tools"), std::string::npos);

    // Browser PUT merges only view preferences and cannot overwrite or clear remembered picker folders.
    bool valid = false;
    ASSERT_TRUE(MergeUiPreferences(R"({"theme":"light","lastDllDir":"C:\\Evil"})", read_back, valid));
    EXPECT_TRUE(valid);
    EXPECT_EQ(read_back.theme, "light");
    EXPECT_EQ(read_back.last_dll_dir, "E:\\Tools\\DLSS");
}

}  // namespace
