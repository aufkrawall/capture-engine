#include "test_config_shared.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

// [Overlay] capture_include_third_party_overlays / screenshot_include_third_party_overlays: the two switches
// behind third-party injected overlay exclusion (common/overlay/third_party_capture_policy.h). Both ship on, so
// an untouched config.ini keeps recording what the display showed, and each key is independent of the other:
// excluding third-party overlays from a recording never changes what a screenshot contains, or vice versa.

namespace {

// The names exactly as config.ini spells them; every assertion below goes through these.
constexpr const char* kCaptureKey = "capture_include_third_party_overlays";
constexpr const char* kScreenshotKey = "screenshot_include_third_party_overlays";

// The [Overlay] invalid-value warnings this load raised for the two keys, in whatever order the loader emitted
// them. Emission order is an implementation detail, so the assertions test membership, never an index.
std::vector<std::string> ThirdPartyOverlayWarnings(const ConfigDiagnostics& diagnostics) {
    std::vector<std::string> keys;
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        if (entry.section == "Overlay" && entry.kind == ConfigDiagnosticKind::kInvalidValue &&
            (entry.key == kCaptureKey || entry.key == kScreenshotKey)) {
            keys.push_back(entry.key);
        }
    }
    return keys;
}

bool Warned(const std::vector<std::string>& keys, const char* key) {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

}  // namespace

// The defaults live on the structs themselves, not in the loader, so every component that builds an
// OverlayConfig or an AppConfig without reading config.ini (the hook, the replay buffer, a settings caller)
// includes third-party overlays until a config says otherwise.
TEST_F(ConfigTest, BareOverlayAndAppConfigDefaultsIncludeThirdPartyOverlays) {
    const OverlayConfig overlay{};
    EXPECT_TRUE(overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(overlay.screenshotIncludeThirdPartyOverlays);

    const AppConfig config{};
    EXPECT_TRUE(config.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(config.overlay.screenshotIncludeThirdPartyOverlays);
}

// A fresh install and a config.ini that predates the keys agree: LoadConfig writes the shipped template for a
// missing file, so both routes must load the same two values, and both keys must be findable in the text.
TEST_F(ConfigTest, ShippedTemplateAndMissingKeysIncludeThirdPartyOverlays) {
    AppConfig fromTemplate;
    LoadConfig(DefaultTemplatePath(), fromTemplate);
    EXPECT_TRUE(fromTemplate.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(fromTemplate.overlay.screenshotIncludeThirdPartyOverlays);

    WriteConfig(
        "[Overlay]\n"
        "enabled=true\n");
    AppConfig withoutKeys;
    LoadConfig(tempConfigFile, withoutKeys);
    EXPECT_TRUE(withoutKeys.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(withoutKeys.overlay.screenshotIncludeThirdPartyOverlays);

    const std::string generatedFile = MakeTestPath("third_party_overlays.ini");
    remove(generatedFile.c_str());
    AppConfig generated;
    LoadConfig(generatedFile, generated);
    EXPECT_TRUE(generated.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(generated.overlay.screenshotIncludeThirdPartyOverlays);
    const std::string generatedText = ReadTextFile(generatedFile);
    EXPECT_NE(generatedText.find("capture_include_third_party_overlays=true"), std::string::npos);
    EXPECT_NE(generatedText.find("screenshot_include_third_party_overlays=true"), std::string::npos);
    remove(generatedFile.c_str());
}

// Each key is read on its own, so a file that sets only the recording switch leaves screenshots including the
// overlay: the missing key falls back to its default instead of following its neighbour.
TEST_F(ConfigTest, SettingOnlyTheVideoKeyLeavesTheScreenshotKeyAtItsDefault) {
    WriteConfig(
        "[Overlay]\n"
        "capture_include_third_party_overlays=false\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_FALSE(config.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(config.overlay.screenshotIncludeThirdPartyOverlays);
}

// Capture-side exclusion only: a recording gets the clean frame while screenshots keep including the overlay.
// An aliased pair cannot pass this and the next test in both orders, because each reads its own value.
TEST_F(ConfigTest, VideoExclusionLeavesScreenshotsIncludingThirdPartyOverlays) {
    WriteConfig(
        "[Overlay]\n"
        "capture_include_third_party_overlays=false\n"
        "screenshot_include_third_party_overlays=true\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_FALSE(config.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(config.overlay.screenshotIncludeThirdPartyOverlays);
}

// Screenshot-side exclusion only, the other direction: the recording is unchanged.
TEST_F(ConfigTest, ScreenshotExclusionLeavesVideoIncludingThirdPartyOverlays) {
    WriteConfig(
        "[Overlay]\n"
        "capture_include_third_party_overlays=true\n"
        "screenshot_include_third_party_overlays=false\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_TRUE(config.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_FALSE(config.overlay.screenshotIncludeThirdPartyOverlays);
}

// The same asymmetry through a [Profile.*] override: the named process records the clean frame and its
// screenshots keep the overlay, while any other process keeps both defaults, so the section reaches its own
// target only.
TEST_F(ConfigTest, ProfileExcludesVideoOverlaysWhileScreenshotsIncludeThem) {
    WriteConfig(
        "[Profile.Recorder]\n"
        "process=recorder-game.exe\n"
        "Overlay.capture_include_third_party_overlays=false\n"
        "Overlay.screenshot_include_third_party_overlays=true\n");

    AppConfig matched;
    LoadConfig(tempConfigFile, matched, "recorder-game.exe");
    EXPECT_FALSE(matched.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(matched.overlay.screenshotIncludeThirdPartyOverlays);

    AppConfig other;
    LoadConfig(tempConfigFile, other, "other-game.exe");
    EXPECT_TRUE(other.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(other.overlay.screenshotIncludeThirdPartyOverlays);
}

// The mirror image: a profile that excludes third-party overlays from screenshots keeps them in the recording.
TEST_F(ConfigTest, ProfileExcludesScreenshotOverlaysWhileVideoIncludesThem) {
    WriteConfig(
        "[Profile.Recorder]\n"
        "process=recorder-game.exe\n"
        "Overlay.capture_include_third_party_overlays=true\n"
        "Overlay.screenshot_include_third_party_overlays=false\n");

    AppConfig matched;
    LoadConfig(tempConfigFile, matched, "recorder-game.exe");
    EXPECT_TRUE(matched.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_FALSE(matched.overlay.screenshotIncludeThirdPartyOverlays);

    AppConfig other;
    LoadConfig(tempConfigFile, other, "other-game.exe");
    EXPECT_TRUE(other.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(other.overlay.screenshotIncludeThirdPartyOverlays);
}

// A profile value beats the global one for the key it names and leaves the other key at the global value: here
// the global excludes third-party overlays from recordings and the profile gives them back for one game, while
// the global screenshot setting stays as it is for both.
TEST_F(ConfigTest, ProfileCanRestoreOneGlobalThirdPartyOverlayKeyOnly) {
    WriteConfig(
        "[Overlay]\n"
        "capture_include_third_party_overlays=false\n"
        "screenshot_include_third_party_overlays=true\n"
        "[Profile.Recorder]\n"
        "process=recorder-game.exe\n"
        "Overlay.capture_include_third_party_overlays=true\n");

    AppConfig matched;
    LoadConfig(tempConfigFile, matched, "recorder-game.exe");
    EXPECT_TRUE(matched.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(matched.overlay.screenshotIncludeThirdPartyOverlays);

    AppConfig other;
    LoadConfig(tempConfigFile, other, "other-game.exe");
    EXPECT_FALSE(other.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(other.overlay.screenshotIncludeThirdPartyOverlays);
}

// The older bare-key form reaches [Overlay] like every other section that reads the name.
TEST_F(ConfigTest, BareProfileKeysReachBothThirdPartyOverlayKeys) {
    WriteConfig(
        "[Profile.Recorder]\n"
        "process=recorder-game.exe\n"
        "capture_include_third_party_overlays=false\n"
        "screenshot_include_third_party_overlays=false\n");

    AppConfig matched;
    LoadConfig(tempConfigFile, matched, "recorder-game.exe");
    EXPECT_FALSE(matched.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_FALSE(matched.overlay.screenshotIncludeThirdPartyOverlays);

    AppConfig other;
    LoadConfig(tempConfigFile, other, "other-game.exe");
    EXPECT_TRUE(other.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(other.overlay.screenshotIncludeThirdPartyOverlays);
}

// A typo must warn under its own key instead of silently reading as "exclude": the loader keeps the documented
// default (true) and names the key. Both keys warn; which of the two the sink reports first is emission order,
// not a contract, so only membership is asserted.
TEST_F(ConfigTest, MalformedThirdPartyOverlayBooleansWarnForBothKeys) {
    WriteConfig(
        "[Overlay]\n"
        "capture_include_third_party_overlays=perhaps\n"
        "screenshot_include_third_party_overlays=perhaps\n");

    AppConfig config;
    ConfigDiagnostics diagnostics;
    LoadConfig(tempConfigFile, config, "", &diagnostics);

    EXPECT_TRUE(config.overlay.captureIncludeThirdPartyOverlays);
    EXPECT_TRUE(config.overlay.screenshotIncludeThirdPartyOverlays);

    const std::vector<std::string> warned = ThirdPartyOverlayWarnings(diagnostics);
    EXPECT_TRUE(Warned(warned, kCaptureKey));
    EXPECT_TRUE(Warned(warned, kScreenshotKey));
    EXPECT_EQ(warned.size(), 2u) << "one warning per key, in either order";
}
