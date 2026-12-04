// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

#include "test_config_shared.h"

#include <string>

#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"

// [UI] is the desktop app's own window (llm-wiki/webui-plan.md section 4.5): three optional keys whose
// documented defaults live in UiConfig. A load of a document without the section must still end at those
// defaults, an explicit value must reach AppConfig, and a value the loader cannot read must fall back with a
// diagnostic. The keys also have to be noted by the loader: a key nobody reads is reported as unknown, which
// would make every shipped [UI] entry a warning.

namespace {

namespace text = ce::config_text;

AppConfig LoadDocument(const std::string& source, ConfigDiagnostics* diagnostics = nullptr) {
    const text::IniDocument document = text::ParseUtf8Ini(source);
    AppConfig config;
    LoadConfigFromDocument(document, config, "", diagnostics);
    return config;
}

const ConfigDiagnostic* Find(const ConfigDiagnostics& diagnostics, const char* section, const char* key) {
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        if (entry.section == section && entry.key == key)
            return &entry;
    }
    return nullptr;
}

}  // namespace

TEST(ConfigUiSectionTest, EmptyDocumentKeepsTheDocumentedDefaults) {
    const AppConfig config = LoadDocument("");

    // A normal launch opens the window, the keys stay hidden and the first-run page is still due.
    EXPECT_TRUE(config.ui.openOnLaunch);
    EXPECT_FALSE(config.ui.showConfigKeys);
    EXPECT_FALSE(config.ui.firstRunDone);
}

TEST(ConfigUiSectionTest, EveryDocumentedKeyReachesTheWindowConfig) {
    const AppConfig config =
        LoadDocument("[UI]\nopen_on_launch=false\nshow_config_keys=true\nfirst_run_done=true\n");

    EXPECT_FALSE(config.ui.openOnLaunch);
    EXPECT_TRUE(config.ui.showConfigKeys);
    EXPECT_TRUE(config.ui.firstRunDone);
}

TEST(ConfigUiSectionTest, InvalidBooleanFallsBackToTheDefaultAndIsReported) {
    ConfigDiagnostics diagnostics;
    const AppConfig config = LoadDocument("[UI]\nopen_on_launch=yes please\n", &diagnostics);

    EXPECT_TRUE(config.ui.openOnLaunch);
    const ConfigDiagnostic* entry = Find(diagnostics, "UI", "open_on_launch");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->kind, ConfigDiagnosticKind::kInvalidValue);
    EXPECT_EQ(entry->severity, ConfigDiagnosticSeverity::kWarning);
    EXPECT_NE(entry->message.find("'yes please'"), std::string::npos) << entry->message;
    EXPECT_NE(entry->message.find("'true'"), std::string::npos) << entry->message;
}

TEST(ConfigUiSectionTest, EveryUiKeyIsKnownToTheUnknownKeyPass) {
    ConfigDiagnostics diagnostics;
    const AppConfig config = LoadDocument(
        "[UI]\nopen_on_launch=true\nshow_config_keys=false\nfirst_run_done=false\n", &diagnostics);

    EXPECT_EQ(diagnostics.Count(ConfigDiagnosticKind::kUnknownKey), 0u);
    EXPECT_EQ(diagnostics.Count(ConfigDiagnosticKind::kUnknownSection), 0u);
    EXPECT_TRUE(config.ui.openOnLaunch);
    EXPECT_FALSE(config.ui.showConfigKeys);
    EXPECT_FALSE(config.ui.firstRunDone);
}
