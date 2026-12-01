#include <gtest/gtest.h>
#include <windows.h>

#include <cstdint>
#include <string>

#include "common/capture/reserved_capture_output.h"
#include "common/config/config.h"
#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"
#include "common/config/replay_buffer_config.h"
#include "common/overlay/hotkey_matcher.h"

// [ReplayBuffer] is two things at once: the documented spellings of a hand-edited config.ini and the
// policies of ce::replay (common/config/replay_buffer_config.h) that decide how much footage is kept,
// where it lives and when the buffer trims. The loader only maps one onto the other, so these tests pin
// the mapping, the policies, the name a saved clip is published under, and the two replay hotkeys: a
// buffer nobody can save would be worthless, and one that saves to the wrong folder or drive is worse
// than none.

namespace {

namespace text = ce::config_text;

AppConfig LoadDocument(const std::string& source, const std::string& process = std::string(),
                       ConfigDiagnostics* diagnostics = nullptr) {
    const text::IniDocument document = text::ParseUtf8Ini(source);
    AppConfig config;
    LoadConfigFromDocument(document, config, process, diagnostics);
    return config;
}

const ConfigDiagnostic* Find(const ConfigDiagnostics& diagnostics, const char* section, const char* key) {
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        if (entry.section == section && entry.key == key)
            return &entry;
    }
    return nullptr;
}

// One boundary rejection: it names the key, quotes the value and states the documented default.
void ExpectRejected(const ConfigDiagnostics& diagnostics, const char* key, const char* value) {
    const ConfigDiagnostic* entry = Find(diagnostics, "ReplayBuffer", key);
    ASSERT_NE(entry, nullptr) << key;
    EXPECT_EQ(entry->kind, ConfigDiagnosticKind::kInvalidValue) << key;
    EXPECT_NE(entry->message.find(value), std::string::npos) << key << ": " << entry->message;
    EXPECT_NE(entry->message.find("'auto'"), std::string::npos) << key << ": " << entry->message;
}

constexpr uint64_t kMb = 1024ull * 1024ull;
constexpr uint64_t kGib = 1024ull * kMb;

const char kAllKeys[] =
    "[ReplayBuffer]\n"
    "auto_start=true\n"
    "duration_seconds=120\n"
    "storage=disk\n"
    "buffer_dir=D:\\ReplayBuffer\n"
    "output_dir=%VIDEOS%\\Replays\n"
    "max_memory_mb=512\n"
    "max_disk_mb=4096\n"
    "clear_after_save=true\n"
    "resume_after_recording=false\n";

}  // namespace

TEST(ReplayBufferConfigTest, MissingSectionKeepsTheDocumentedDefaults) {
    const AppConfig config = LoadDocument("[Video]\nfps=60\n");

    EXPECT_FALSE(config.replayBuffer.autoStart);
    EXPECT_EQ(config.replayBuffer.durationSeconds, ce::replay::kDefaultDurationSeconds);
    EXPECT_EQ(config.replayBuffer.durationSeconds, 30u);
    EXPECT_EQ(config.replayBuffer.storage, ce::replay::StorageMode::kRam);
    EXPECT_TRUE(config.replayBuffer.bufferDir.empty());
    EXPECT_TRUE(config.replayBuffer.outputDir.empty());
    EXPECT_TRUE(config.replayBuffer.maxMemoryAuto);
    EXPECT_EQ(config.replayBuffer.maxMemoryMb, 0u);
    EXPECT_TRUE(config.replayBuffer.maxDiskAuto);
    EXPECT_EQ(config.replayBuffer.maxDiskMb, 0u);
    EXPECT_FALSE(config.replayBuffer.clearAfterSave);
    EXPECT_TRUE(config.replayBuffer.resumeAfterRecording);
}

TEST(ReplayBufferConfigTest, EveryDocumentedKeyReachesTheModelAndTheMediaRolesView) {
    const AppConfig config = LoadDocument(kAllKeys);

    EXPECT_TRUE(config.replayBuffer.autoStart);
    EXPECT_EQ(config.replayBuffer.durationSeconds, 120u);
    EXPECT_EQ(config.replayBuffer.storage, ce::replay::StorageMode::kDisk);
    EXPECT_EQ(config.replayBuffer.bufferDir, "D:\\ReplayBuffer");
    EXPECT_EQ(config.replayBuffer.outputDir, "%VIDEOS%\\Replays");
    EXPECT_FALSE(config.replayBuffer.maxMemoryAuto);
    EXPECT_EQ(config.replayBuffer.maxMemoryMb, 512u);
    EXPECT_FALSE(config.replayBuffer.maxDiskAuto);
    EXPECT_EQ(config.replayBuffer.maxDiskMb, 4096u);
    EXPECT_TRUE(config.replayBuffer.clearAfterSave);
    EXPECT_FALSE(config.replayBuffer.resumeAfterRecording);

    // The media role encodes with [Video].replayBuffer; two views of one session must not diverge.
    EXPECT_TRUE(config.video.replayBuffer == config.replayBuffer);
    EXPECT_EQ(config.video.replayBuffer.durationSeconds, 120u);
    EXPECT_EQ(config.video.replayBuffer.storage, ce::replay::StorageMode::kDisk);
}

TEST(ReplayBufferConfigTest, StorageAcceptsTheDocumentedSpellingsCaseInsensitively) {
    EXPECT_EQ(LoadDocument("[ReplayBuffer]\nstorage=DISK\n").replayBuffer.storage,
              ce::replay::StorageMode::kDisk);
    EXPECT_EQ(LoadDocument("[ReplayBuffer]\nstorage=Ram\n").replayBuffer.storage,
              ce::replay::StorageMode::kRam);
    // An empty value is the model default, not a rejected value.
    EXPECT_EQ(LoadDocument("[ReplayBuffer]\nstorage=\n").replayBuffer.storage, ce::replay::StorageMode::kRam);
}

TEST(ReplayBufferConfigTest, InvalidStorageFallsBackToRamAndIsReported) {
    ConfigDiagnostics diagnostics;
    const AppConfig config = LoadDocument("[ReplayBuffer]\nstorage=ssd\n", "", &diagnostics);

    EXPECT_EQ(config.replayBuffer.storage, ce::replay::StorageMode::kRam);
    const ConfigDiagnostic* entry = Find(diagnostics, "ReplayBuffer", "storage");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->kind, ConfigDiagnosticKind::kInvalidValue);
    EXPECT_NE(entry->message.find("'ssd'"), std::string::npos) << entry->message;
    EXPECT_NE(entry->message.find("'ram'"), std::string::npos) << entry->message;
    // The fallback reaches the media role too, or the encoder would buffer somewhere the overlay
    // does not report.
    EXPECT_EQ(config.video.replayBuffer.storage, ce::replay::StorageMode::kRam);
}

TEST(ReplayBufferConfigTest, DurationIsBoundedToTheDocumentedRange) {
    EXPECT_EQ(LoadDocument("[ReplayBuffer]\nduration_seconds=5\n").replayBuffer.durationSeconds, 5u);
    EXPECT_EQ(LoadDocument("[ReplayBuffer]\nduration_seconds=3600\n").replayBuffer.durationSeconds, 3600u);

    for (const char* rejected : {"4", "3601", "not-a-number"}) {
        SCOPED_TRACE(rejected);
        ConfigDiagnostics diagnostics;
        const AppConfig config =
            LoadDocument(std::string("[ReplayBuffer]\nduration_seconds=") + rejected + "\n", "", &diagnostics);
        EXPECT_EQ(config.replayBuffer.durationSeconds, ce::replay::kDefaultDurationSeconds);
        const ConfigDiagnostic* entry = Find(diagnostics, "ReplayBuffer", "duration_seconds");
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->kind, ConfigDiagnosticKind::kInvalidValue);
        EXPECT_NE(entry->message.find("'30'"), std::string::npos) << entry->message;
    }
}

TEST(ReplayBufferConfigTest, AutomaticMemoryCapIsTheDefaultAndTheFallback) {
    for (const char* spelling : {"auto", "AUTO", ""}) {
        SCOPED_TRACE(spelling);
        const AppConfig config = LoadDocument(std::string("[ReplayBuffer]\nmax_memory_mb=") + spelling + "\n");
        EXPECT_TRUE(config.replayBuffer.maxMemoryAuto);
        EXPECT_EQ(config.replayBuffer.maxMemoryMb, 0u);
    }

    const AppConfig explicitCap = LoadDocument("[ReplayBuffer]\nmax_memory_mb=1024\n");
    EXPECT_FALSE(explicitCap.replayBuffer.maxMemoryAuto);
    EXPECT_EQ(explicitCap.replayBuffer.maxMemoryMb, 1024u);
}

TEST(ReplayBufferConfigTest, AnUnusableMemoryCapWarnsAndReturnsToAutomatic) {
    // 0 and 32 are below the documented 64 MB floor, 65537 above the ceiling; none of them may leave the
    // buffer without a cap, which is what maxMemoryAuto=false with maxMemoryMb=0 would mean. 1GB quotes
    // the value as the user wrote it, not the lowercased form the comparison folds to.
    for (const char* rejected : {"0", "32", "65537", "lots", "1GB"}) {
        SCOPED_TRACE(rejected);
        ConfigDiagnostics diagnostics;
        const AppConfig config =
            LoadDocument(std::string("[ReplayBuffer]\nmax_memory_mb=") + rejected + "\n", "", &diagnostics);
        EXPECT_TRUE(config.replayBuffer.maxMemoryAuto);
        EXPECT_EQ(config.replayBuffer.maxMemoryMb, 0u);
        ExpectRejected(diagnostics, "max_memory_mb", rejected);
    }
}

TEST(ReplayBufferConfigTest, DiskCapTreatsZeroAndEmptyAsNoExplicitCap) {
    for (const char* spelling : {"auto", "", "0"}) {
        SCOPED_TRACE(spelling);
        const AppConfig config = LoadDocument(std::string("[ReplayBuffer]\nmax_disk_mb=") + spelling + "\n");
        EXPECT_TRUE(config.replayBuffer.maxDiskAuto);
        EXPECT_EQ(config.replayBuffer.maxDiskMb, 0u);
    }

    const AppConfig explicitCap = LoadDocument("[ReplayBuffer]\nmax_disk_mb=256\n");
    EXPECT_FALSE(explicitCap.replayBuffer.maxDiskAuto);
    EXPECT_EQ(explicitCap.replayBuffer.maxDiskMb, 256u);
}

TEST(ReplayBufferConfigTest, AnUnusableDiskCapWarnsAndReturnsToAutomatic) {
    // 255 is below the documented 256 MB floor, 1048577 above the ceiling; 2TB keeps its capitalization
    // in the warning.
    for (const char* rejected : {"255", "1048577", "2TB"}) {
        SCOPED_TRACE(rejected);
        ConfigDiagnostics diagnostics;
        const AppConfig config =
            LoadDocument(std::string("[ReplayBuffer]\nmax_disk_mb=") + rejected + "\n", "", &diagnostics);
        EXPECT_TRUE(config.replayBuffer.maxDiskAuto);
        EXPECT_EQ(config.replayBuffer.maxDiskMb, 0u);
        ExpectRejected(diagnostics, "max_disk_mb", rejected);
    }
}

TEST(ReplayBufferConfigTest, AProfileOverridesTheSectionAndLeavesTheGlobalValuesAlone) {
    const std::string source =
        "[ReplayBuffer]\n"
        "duration_seconds=60\n"
        "storage=ram\n"
        "[Profile.Game]\n"
        "process=game.exe\n"
        "ReplayBuffer.duration_seconds=180\n"
        "ReplayBuffer.storage=disk\n"
        "ReplayBuffer.buffer_dir=D:\\GameBuffer\n";

    ConfigDiagnostics matched;
    const AppConfig overridden = LoadDocument(source, "game.exe", &matched);
    EXPECT_EQ(overridden.replayBuffer.durationSeconds, 180u);
    EXPECT_EQ(overridden.replayBuffer.storage, ce::replay::StorageMode::kDisk);
    EXPECT_EQ(overridden.replayBuffer.bufferDir, "D:\\GameBuffer");
    EXPECT_EQ(overridden.video.replayBuffer.durationSeconds, 180u);
    // A key the profile does not override keeps its global value.
    EXPECT_TRUE(overridden.replayBuffer.resumeAfterRecording);
    EXPECT_EQ(matched.Count(ConfigDiagnosticKind::kInvalidValue), 0u) << matched.entries.size();
    EXPECT_EQ(matched.Count(ConfigDiagnosticKind::kUnknownKey), 0u) << matched.entries.size();

    const AppConfig unmatched = LoadDocument(source, "other.exe");
    EXPECT_EQ(unmatched.replayBuffer.durationSeconds, 60u);
    EXPECT_EQ(unmatched.replayBuffer.storage, ce::replay::StorageMode::kRam);
    EXPECT_TRUE(unmatched.replayBuffer.bufferDir.empty());
}

TEST(ReplayBufferConfigTest, TheSectionAndItsProfileOverridesAreKnownKeysToTheLoader) {
    // Every key reaches the ConfigReader, so unknown-key detection (and with it the settings API's
    // validation of a candidate document) knows the whole section, in the global section and as a
    // profile override.
    const std::string source = std::string(kAllKeys) +
                               "[Profile.Game]\n"
                               "process=game.exe\n"
                               "ReplayBuffer.duration_seconds=90\n"
                               "ReplayBuffer.max_disk_mb=2048\n";
    ConfigDiagnostics diagnostics;
    LoadDocument(source, "game.exe", &diagnostics);

    EXPECT_EQ(diagnostics.Count(ConfigDiagnosticKind::kUnknownKey), 0u) << diagnostics.entries.size();
    EXPECT_EQ(diagnostics.Count(ConfigDiagnosticKind::kUnknownSection), 0u) << diagnostics.entries.size();
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        EXPECT_EQ(entry.section.find("ReplayBuffer"), std::string::npos) << entry.section;
        EXPECT_EQ(entry.key.find("ReplayBuffer"), std::string::npos) << entry.key;
    }
}

TEST(ReplayBufferPolicyTest, AutomaticMemoryCapStaysWithinASafeShareOfRam) {
    // 25% of physical RAM, but never more than half of what is currently available.
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(16 * kGib, 8 * kGib), 4096u);  // both bounds meet at 4 GiB
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(8 * kGib, 6 * kGib), 2048u);   // the total RAM binds
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(16 * kGib, 1 * kGib), 512u);   // the free RAM binds
    // The ceiling protects a long buffer from reserving a whole workstation's memory.
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(256 * kGib, 256 * kGib), ce::replay::kAutoMemoryCeilingMb);
    // The floor still allows a few seconds of a high-bitrate clip on a small machine.
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(512 * kMb, 512 * kMb), ce::replay::kAutoMemoryFloorMb);
    // An unknown available amount cannot halve the budget.
    EXPECT_EQ(ce::replay::ComputeAutoMaxMemoryMb(16 * kGib, 0), 4096u);
}

TEST(ReplayBufferPolicyTest, ResolvedMemoryBudgetIsClampedAndAutomaticWhenAskedFor) {
    ce::replay::Config config;
    config.maxMemoryAuto = false;
    config.maxMemoryMb = 512;
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 16 * kGib, 16 * kGib), 512u * kMb);

    // A hand-edited value below the floor would stop a replay buffer from holding any footage.
    config.maxMemoryMb = 1;
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 16 * kGib, 16 * kGib),
              static_cast<uint64_t>(ce::replay::kMinMemoryMb) * kMb);
    config.maxMemoryMb = 1000000;
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 16 * kGib, 16 * kGib),
              static_cast<uint64_t>(ce::replay::kMaxMemoryMb) * kMb);

    config.maxMemoryAuto = true;
    config.maxMemoryMb = 512;  // ignored while automatic
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 8 * kGib, 6 * kGib), 2048u * kMb);
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 16 * kGib, 8 * kGib), 4096u * kMb);
    // Whatever the machine, an automatic budget still cannot exceed the ceiling.
    EXPECT_EQ(ce::replay::ResolveMaxMemoryBytes(config, 256 * kGib, 128 * kGib),
              static_cast<uint64_t>(ce::replay::kAutoMemoryCeilingMb) * kMb);
}

TEST(ReplayBufferPolicyTest, ExplicitDiskBudgetIsZeroWhenAutomatic) {
    ce::replay::Config config;
    EXPECT_EQ(ce::replay::ResolveMaxDiskBytes(config), 0ull);  // auto = duration-bounded

    config.maxDiskAuto = false;
    config.maxDiskMb = 4096;
    EXPECT_EQ(ce::replay::ResolveMaxDiskBytes(config), 4096u * kMb);

    config.maxDiskMb = 0;
    EXPECT_EQ(ce::replay::ResolveMaxDiskBytes(config), 0ull);
}

TEST(ReplayBufferPolicyTest, BufferEstimateCoversAllTracksPlusOneKeyframeOfMargin) {
    // 30 s + one 2 s GOP at 60 Mbit/s video and two 320 kbit/s audio tracks.
    const uint64_t sixtyMegabit = 60000000ull;
    EXPECT_EQ(ce::replay::EstimateBufferBytes(30, static_cast<int64_t>(sixtyMegabit), 2),
              7580000ull * 32ull);

    // Without audio and with a longer keyframe interval the margin grows with it.
    EXPECT_EQ(ce::replay::EstimateBufferBytes(10, 8000000, 0, 320000, 5), 15000000ull);

    // A duration outside the documented range is clamped, never trusted.
    EXPECT_EQ(ce::replay::EstimateBufferBytes(0, 8000000, 0, 320000, 1), 6000000ull);
    EXPECT_EQ(ce::replay::EstimateBufferBytes(10000, 8000000, 0, 320000, 1),
              static_cast<uint64_t>(ce::replay::kMaxDurationSeconds + 1) * 1000000ull);

    // No video and no audio bitrate means no estimate rather than a negative one.
    EXPECT_EQ(ce::replay::EstimateBufferBytes(30, 0, 0), 0ull);
    EXPECT_EQ(ce::replay::EstimateBufferBytes(30, -1, 0), 0ull);
}

TEST(ReplayBufferPolicyTest, ReplaySessionsAlwaysGetAKeyframeInterval) {
    // keyframe_interval=0 means "the encoder decides"; a saved clip must still start within one GOP.
    EXPECT_EQ(ce::replay::ResolveReplayKeyframeIntervalSeconds(0),
              ce::replay::kDefaultReplayKeyframeIntervalSeconds);
    EXPECT_EQ(ce::replay::ResolveReplayKeyframeIntervalSeconds(2), 2);
    EXPECT_EQ(ce::replay::ResolveReplayKeyframeIntervalSeconds(1), 1);
}

TEST(ReplayOutputPrefixTest, ASavedClipIsNamedForTheProfileItCameFrom) {
    using ce::capture_output::RecordingOutputPrefix;

    // Without a profile the default prefix is used unchanged.
    EXPECT_EQ(RecordingOutputPrefix("", L"capture_replay"), L"capture_replay");
    EXPECT_EQ(RecordingOutputPrefix("   ", L"capture_replay"), L"capture_replay");
    EXPECT_EQ(RecordingOutputPrefix("hots", L"capture_replay"), L"hots_replay");
    EXPECT_EQ(RecordingOutputPrefix("Strange Brigade DX12", L"capture_replay"), L"Strange Brigade DX12_replay");
    // Sanitizing is shared with the recording prefix.
    EXPECT_EQ(RecordingOutputPrefix("Game: Subtitle / DX12", L"capture_replay"), L"Game_ Subtitle _ DX12_replay");
}

TEST(ReplayOutputPrefixTest, Utf8ProfileNamesSurviveIntoTheSavedClipName) {
    using ce::capture_output::RecordingOutputPrefix;

    // "geemu" (game) in katakana, written as escapes so the file stays ASCII.
    const std::string japanese = "\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0";
    EXPECT_EQ(RecordingOutputPrefix(japanese, L"capture_replay"), L"\u30B2\u30FC\u30E0_replay");

    const std::string western = "Pok\xC3\xA9mon";
    EXPECT_EQ(RecordingOutputPrefix(western, L"capture_replay"), L"Pok\u00E9mon_replay");
}

TEST(ReplayOutputPrefixTest, ALongProfileNameKeepsTheSuffixWithinTheLengthBudget) {
    using ce::capture_output::RecordingOutputPrefix;

    const std::string longName(100, 'x');
    const std::wstring prefix = RecordingOutputPrefix(longName, L"capture_replay");
    // Same 64-character budget as a recording prefix: 57 profile characters plus "_replay".
    EXPECT_EQ(prefix.size(), 64u);
    EXPECT_EQ(prefix, std::wstring(57, L'x') + L"_replay");
    EXPECT_EQ(prefix.substr(57), L"_replay");

    // Truncation never splits a surrogate pair; the emoji is dropped whole.
    const std::string emoji = "\xF0\x9F\x98\x80";
    EXPECT_EQ(RecordingOutputPrefix(std::string(56, 'x') + emoji, L"capture_replay"),
              std::wstring(56, L'x') + L"_replay");

    // A truncated name that ends in whitespace keeps that whitespace out of the filename.
    EXPECT_EQ(RecordingOutputPrefix(std::string(56, 'x') + " ", L"capture_replay"),
              std::wstring(56, L'x') + L"_replay");
}

TEST(ReplayHotkeyTest, TheDocumentedDefaultsAreTheTwoReplayCombinations) {
    const AppConfig config = LoadDocument("[Video]\nfps=60\n");

    // CTRL+5 saves, CTRL+6 starts/stops buffering; both parse like any other optional hotkey.
    EXPECT_EQ(config.hotkeySaveReplay.vkey, '5');
    EXPECT_TRUE(config.hotkeySaveReplay.ctrl);
    EXPECT_FALSE(config.hotkeySaveReplay.shift || config.hotkeySaveReplay.alt || config.hotkeySaveReplay.win);
    EXPECT_EQ(config.hotkeyToggleReplay.vkey, '6');
    EXPECT_TRUE(config.hotkeyToggleReplay.ctrl);
    EXPECT_FALSE(config.hotkeyToggleReplay.shift || config.hotkeyToggleReplay.alt || config.hotkeyToggleReplay.win);
}

TEST(ReplayHotkeyTest, TheCombinationsComeFromTheSectionAndEmptyDisablesThem) {
    const AppConfig rebound = LoadDocument("[Hotkeys]\nsave_replay=Alt+F5\ntoggle_replay=CTRL+SHIFT+6\n");
    EXPECT_EQ(rebound.hotkeySaveReplay.vkey, VK_F5);
    EXPECT_TRUE(rebound.hotkeySaveReplay.alt);
    EXPECT_EQ(rebound.hotkeyToggleReplay.vkey, '6');
    EXPECT_TRUE(rebound.hotkeyToggleReplay.ctrl && rebound.hotkeyToggleReplay.shift);

    const AppConfig disabled = LoadDocument("[Hotkeys]\nsave_replay=\ntoggle_replay=\n");
    EXPECT_EQ(disabled.hotkeySaveReplay.vkey, 0);
    EXPECT_EQ(disabled.hotkeyToggleReplay.vkey, 0);

    // A spelling that resolves to no key stays disabled, like the other optional hotkeys.
    for (const char* broken : {"Ctrl+F99", "bogus"}) {
        SCOPED_TRACE(broken);
        const AppConfig config = LoadDocument(std::string("[Hotkeys]\nsave_replay=") + broken + "\n");
        EXPECT_EQ(config.hotkeySaveReplay.vkey, 0);
    }
}

namespace {

HotkeyOwnership OwnsReplayOnly() {
    HotkeyOwnership ownership;
    ownership.saveReplay = true;
    ownership.toggleReplay = true;
    return ownership;
}

HotkeyModifierState Ctrl() {
    HotkeyModifierState modifiers;
    modifiers.ctrl = true;
    return modifiers;
}

}  // namespace

TEST(ReplayHotkeyTest, TheBindingTableServesBothCombinations) {
    AppConfig config = LoadDocument("[Video]\nfps=60\n");
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, OwnsReplayOnly(), bindings, kMaxHotkeyBindings);

    ASSERT_EQ(count, 2u);
    EXPECT_EQ(bindings[0].id, HOTKEY_ID_SAVE_REPLAY);
    EXPECT_EQ(bindings[0].vkey, '5');
    EXPECT_TRUE(bindings[0].ctrl);
    EXPECT_EQ(bindings[1].id, HOTKEY_ID_TOGGLE_REPLAY);
    EXPECT_EQ(bindings[1].vkey, '6');
    EXPECT_TRUE(bindings[1].ctrl);
}

TEST(ReplayHotkeyTest, AReplayHotkeyThisProcessDoesNotOwnIsNeverServed) {
    // Losing RegisterHotKey to another application must not let the keyboard hook take the combination
    // away from it.
    const AppConfig config = LoadDocument("[Video]\nfps=60\n");
    HotkeyOwnership ownership;
    ownership.saveReplay = true;

    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, ownership, bindings, kMaxHotkeyBindings);

    ASSERT_EQ(count, 1u);
    EXPECT_EQ(bindings[0].id, HOTKEY_ID_SAVE_REPLAY);

    HotkeyMatcher matcher;
    EXPECT_EQ(matcher.Observe(bindings, count, '6', HotkeyKeyAction::KeyDown, Ctrl()).id, 0);
    EXPECT_EQ(matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyDown, Ctrl()).id, HOTKEY_ID_SAVE_REPLAY);
}

TEST(ReplayHotkeyTest, CtrlFiveFiresOnceAndConsumesTheKey) {
    AppConfig config = LoadDocument("[Video]\nfps=60\n");
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, OwnsReplayOnly(), bindings, kMaxHotkeyBindings);
    ASSERT_EQ(count, 2u);

    HotkeyMatcher matcher;

    const HotkeyMatchResult save = matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyDown, Ctrl());
    EXPECT_EQ(save.id, HOTKEY_ID_SAVE_REPLAY);
    // Consumption is what keeps one press from also arriving as WM_HOTKEY and saving twice.
    EXPECT_TRUE(save.swallow);
    // MOD_NOREPEAT parity: holding the key does not save again.
    EXPECT_EQ(matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyDown, Ctrl()).id, 0);
    EXPECT_TRUE(matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyUp, Ctrl()).swallow);

    const HotkeyMatchResult toggle = matcher.Observe(bindings, count, '6', HotkeyKeyAction::KeyDown, Ctrl());
    EXPECT_EQ(toggle.id, HOTKEY_ID_TOGGLE_REPLAY);
    EXPECT_TRUE(toggle.swallow);

    // The modifier set is matched exactly, like RegisterHotKey does.
    HotkeyModifierState ctrlShift;
    ctrlShift.ctrl = true;
    ctrlShift.shift = true;
    EXPECT_EQ(matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyDown, ctrlShift).id, 0);
    EXPECT_EQ(matcher.Observe(bindings, count, '5', HotkeyKeyAction::KeyDown, HotkeyModifierState()).id, 0);
}
