#include <gtest/gtest.h>
#include <windows.h>

#include <filesystem>
#include <set>
#include <string>

#include "common/config/config.h"
#include "runtime/desktop/hotkey_input_hook.h"
#include "source_fragment_reader.h"

// SetWindowsHookEx's hMod is the module containing the hook procedure. While the runtime is linked
// into the executable that is the executable itself, which is what the hook always passed; a DLL
// build answers with the DLL (checked by hand with an exe + DLL probe, see the commit message).
TEST(HotkeyInputHookModuleTest, ExecutableHostedHookNamesTheExecutable) {
    const HMODULE module = HotkeyInputHookModule();
    ASSERT_NE(module, nullptr);
    EXPECT_EQ(module, GetModuleHandleW(nullptr));
}

TEST(HotkeyInputHookModuleTest, HookIsInactiveUntilStarted) {
    EXPECT_FALSE(IsHotkeyInputHookActive());
    EXPECT_EQ(GetHotkeyInputHookDeliveredCount(), 0u);
    StopHotkeyInputHook();  // stopping a hook that never started is a no-op
    EXPECT_FALSE(IsHotkeyInputHookActive());
}

namespace {

// The capture is one per process, like the hook it belongs to, so every test starts from nothing and
// leaves nothing behind. An end the test did not take would make the next begin busy.
class HotkeyCaptureTest : public ::testing::Test {
protected:
    void TearDown() override {
        CancelHotkeyCapture();
        HotkeyCaptureEvent discarded;
        TakeHotkeyCaptureEnd(discarded);
        DiscardHotkeyCapture();
        ASSERT_FALSE(IsHotkeyCaptureArmed());
    }
};

// An arbitrary GetTickCount64 reading: every deadline in these tests is relative to the value it
// passes in, so nothing waits for a real clock.
constexpr uint64_t kNowMs = 1'000'000;

HotkeyModifierState Mods(bool ctrl = false, bool shift = false, bool alt = false, bool win = false) {
    HotkeyModifierState modifiers;
    modifiers.ctrl = ctrl;
    modifiers.shift = shift;
    modifiers.alt = alt;
    modifiers.win = win;
    return modifiers;
}

// `false` is the hook's verdict for a callback that answered in time, which every test here assumes unless it drives a
// delayed callback explicitly.
HotkeyCaptureKey Down(int vkey, const HotkeyModifierState& modifiers = HotkeyModifierState()) {
    return ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, vkey, modifiers, kNowMs, false);
}

HotkeyCaptureKey Up(int vkey, const HotkeyModifierState& modifiers = HotkeyModifierState()) {
    return ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyUp, vkey, modifiers, kNowMs, false);
}

std::string ComboText(int vkey, const HotkeyModifierState& modifiers) {
    char buffer[kHotkeyComboTextCapacity] = {};
    const size_t length = WriteHotkeyComboText(buffer, sizeof(buffer), vkey, modifiers);
    return std::string(buffer, length);
}

// Runs one key press through the hook's capture step and returns what it recorded.
HotkeyCaptureEvent Capture(int vkey, const HotkeyModifierState& modifiers) {
    EXPECT_TRUE(Down(vkey, modifiers).consume);
    HotkeyCaptureEvent event;
    EXPECT_TRUE(TakeHotkeyCaptureEnd(event));
    return event;
}

void ExpectModifiers(const HotkeyModifierState& modifiers, bool ctrl, bool shift, bool alt, bool win) {
    EXPECT_EQ(modifiers.ctrl, ctrl);
    EXPECT_EQ(modifiers.shift, shift);
    EXPECT_EQ(modifiers.alt, alt);
    EXPECT_EQ(modifiers.win, win);
}

// The hook may not ask Windows for the key state inside its callback: the callback runs before the asynchronous
// state is updated, and a key the capture consumes never updates it at all. The chord's modifiers therefore have to
// come from the modifier keys the hook itself observed.
TEST(HotkeyModifierTrackerTest, FollowsEachModifierSideAndKeepsOtherKeysOut) {
    HotkeyModifierTracker tracker;
    ExpectModifiers(tracker.State(), false, false, false, false);

    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LCONTROL);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_RCONTROL);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_LCONTROL);
    ExpectModifiers(tracker.State(), true, false, false, false);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_RCONTROL);
    ExpectModifiers(tracker.State(), false, false, false, false);

    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LSHIFT);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_RSHIFT);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_LSHIFT);
    ExpectModifiers(tracker.State(), false, true, false, false);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_RSHIFT);
    ExpectModifiers(tracker.State(), false, false, false, false);

    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LMENU);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_RMENU);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_LMENU);
    ExpectModifiers(tracker.State(), false, false, true, false);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_RMENU);
    ExpectModifiers(tracker.State(), false, false, false, false);

    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LWIN);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_RWIN);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_LWIN);
    ExpectModifiers(tracker.State(), false, false, false, true);
    tracker.Observe(HotkeyKeyAction::KeyUp, VK_RWIN);
    ExpectModifiers(tracker.State(), false, false, false, false);

    // An ordinary key, including its auto-repeat, is not a modifier.
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LSHIFT);
    tracker.Observe(HotkeyKeyAction::KeyDown, '7');
    tracker.Observe(HotkeyKeyAction::KeyDown, '7');
    ExpectModifiers(tracker.State(), false, true, false, false);
}

// The release of a modifier that goes up on the secure desktop (Win+L, Ctrl+Alt+Del, UAC) never reaches the hook. The
// next event has to see the modifier up, or every plain hotkey stops matching until the user taps that modifier.
TEST(HotkeyModifierTrackerTest, AReleaseTheHookNeverSawDoesNotLeaveTheModifierDown) {
    std::set<int> down;
    const auto isDown = [&down](int vkey) { return down.count(vkey) != 0; };
    const auto notConsumed = [](int) { return false; };
    HotkeyModifierTracker tracker;
    const auto press = [&](int vkey) {
        tracker.SyncWithSystem(isDown, notConsumed);
        tracker.Observe(HotkeyKeyAction::KeyDown, vkey);
        down.insert(vkey);  // Windows updates its state after the callback
    };

    press(VK_LWIN);
    ExpectModifiers(tracker.State(), false, false, false, true);
    press('L');
    down.clear();  // both released on the lock screen
    press('9');
    ExpectModifiers(tracker.State(), false, false, false, false);

    AppConfig config;
    config.hotkeyStartStop = {'9', false, false, false, false};
    HotkeyOwnership ownership;
    ownership.record = true;
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, ownership, bindings, kMaxHotkeyBindings);
    HotkeyMatcher matcher;
    EXPECT_EQ(matcher.Observe(bindings, count, '9', HotkeyKeyAction::KeyDown, tracker.State()).id, HOTKEY_ID_RECORD);

    // The other way round: a press the hook missed counts as held, as it did when the hook started.
    down = {VK_RCONTROL};
    tracker.SyncWithSystem(isDown, notConsumed);
    ExpectModifiers(tracker.State(), true, false, false, false);
}

// Windows never saw a press the capture consumed, so its "up" says nothing about that key.
TEST(HotkeyModifierTrackerTest, TheSystemStateDoesNotOverruleAConsumedModifier) {
    const auto nothingDown = [](int) { return false; };
    HotkeyModifierTracker tracker;
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LCONTROL);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LSHIFT);
    tracker.SyncWithSystem(nothingDown, [](int vkey) { return vkey == VK_LCONTROL; });
    ExpectModifiers(tracker.State(), true, false, false, false);
}

// The chord text is the answer a client writes into [Hotkeys], so the loader has to read back exactly
// the combination that was pressed: a chord the loader refuses would be a broken hotkey field.
TEST_F(HotkeyCaptureTest, ComboTextIsTheSpellingTheHotkeysParserAccepts) {
    struct Case {
        int vkey;
        HotkeyModifierState modifiers;
        const char* text;
    };
    const Case cases[] = {
        {'9', Mods(true), "CTRL+9"},
        {VK_F10, Mods(true, true), "CTRL+SHIFT+F10"},
        {VK_F9, Mods(), "F9"},
        {VK_SPACE, Mods(false, false, true), "ALT+SPACE"},
        {VK_NUMPAD5, Mods(), "NUMPAD5"},
        {VK_OEM_MINUS, Mods(true), "CTRL+MINUS"},
        {VK_SNAPSHOT, Mods(), "PRINTSCREEN"},
        {VK_F24, Mods(false, false, false, true), "WIN+F24"},
        {VK_PRIOR, Mods(true, true, true, true), "CTRL+SHIFT+ALT+WIN+PAGEUP"},
    };
    for (const Case& entry : cases) {
        const std::string text = ComboText(entry.vkey, entry.modifiers);
        EXPECT_EQ(text, entry.text) << "vk=" << entry.vkey;
        const AppConfig::HotkeyConfig parsed = ParseHotkey(text);
        EXPECT_EQ(parsed.vkey, entry.vkey) << text;
        EXPECT_EQ(parsed.ctrl, entry.modifiers.ctrl) << text;
        EXPECT_EQ(parsed.shift, entry.modifiers.shift) << text;
        EXPECT_EQ(parsed.alt, entry.modifiers.alt) << text;
        EXPECT_EQ(parsed.win, entry.modifiers.win) << text;
    }
}

TEST_F(HotkeyCaptureTest, KeysWithoutAConfigSpellingHaveNoChordText) {
    // A modifier is never a chord's key, and the loader has no word for these: publishing them would
    // hand the client a combination the parser refuses.
    for (const int vkey : {VK_CONTROL, VK_LCONTROL, VK_SHIFT, VK_LWIN, VK_MENU, VK_MEDIA_PLAY_PAUSE, VK_VOLUME_UP, 0,
                           0xFE}) {
        EXPECT_FALSE(IsHotkeyChordKey(vkey)) << "vk=" << vkey;
        EXPECT_EQ(ComboText(vkey, Mods(true)), std::string()) << "vk=" << vkey;
    }
    EXPECT_TRUE(IsHotkeyChordKey('A'));
    EXPECT_TRUE(IsHotkeyChordKey(VK_F1));
    // Too small a buffer writes nothing rather than a cut combination.
    char one[1] = {};
    EXPECT_EQ(WriteHotkeyComboText(one, sizeof(one), 'A', Mods()), 0u);
    EXPECT_EQ(one[0], '\0');
    EXPECT_EQ(WriteHotkeyComboText(nullptr, 8, 'A', Mods()), 0u);
}

TEST_F(HotkeyCaptureTest, BeginConsumesEveryKeyAndPublishesTheChordOnce) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_TRUE(IsHotkeyCaptureArmed());

    // A modifier is part of the chord, never the chord: it is consumed and the capture waits on.
    const HotkeyCaptureKey shift = Down(VK_LSHIFT, Mods(false, true));
    EXPECT_TRUE(shift.consume);
    HotkeyCaptureEvent early;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(early));

    const HotkeyCaptureEvent event = Capture('9', Mods(true, true));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(event.vkey, '9');
    EXPECT_TRUE(event.modifiers.ctrl);
    EXPECT_TRUE(event.modifiers.shift);
    EXPECT_FALSE(IsHotkeyCaptureArmed());
    // Exactly one end per begin: the second take finds nothing.
    HotkeyCaptureEvent again;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(again));
}

TEST_F(HotkeyCaptureTest, EscapeCancelsAndRecordsNothing) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    const HotkeyCaptureEvent event = Capture(VK_ESCAPE, Mods());
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Canceled);
    EXPECT_FALSE(IsHotkeyCaptureArmed());
}

TEST_F(HotkeyCaptureTest, TheCaptureEndsAtItsDeadlineEvenWithoutAKey) {
    ASSERT_TRUE(BeginHotkeyCapture(50, kNowMs));
    EXPECT_EQ(HotkeyCaptureRemainingMs(kNowMs), 50u);
    EXPECT_EQ(HotkeyCaptureRemainingMs(kNowMs + 20), 30u);
    EXPECT_EQ(HotkeyCaptureRemainingMs(kNowMs + 50), 0u);

    ExpireHotkeyCapture(kNowMs + 49);
    HotkeyCaptureEvent early;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(early));
    EXPECT_TRUE(IsHotkeyCaptureArmed());

    ExpireHotkeyCapture(kNowMs + 50);
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::TimedOut);
    EXPECT_EQ(event.vkey, 0);
    EXPECT_FALSE(IsHotkeyCaptureArmed());
}

TEST_F(HotkeyCaptureTest, AKeyThatArrivesAfterTheDeadlineBelongsToTheApplicationAgain) {
    ASSERT_TRUE(BeginHotkeyCapture(50, kNowMs));
    const HotkeyCaptureKey late =
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, '9', Mods(true), kNowMs + 60, false);
    EXPECT_FALSE(late.consume);
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::TimedOut);
}

TEST_F(HotkeyCaptureTest, ASecondBeginWhileArmedIsRefused) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_FALSE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_TRUE(IsHotkeyCaptureArmed());

    // Until the end has been taken the capture is still the running one: a begin cannot take its slot. The press is
    // driven directly rather than through Capture(), which takes the end as part of its own contract - using it here
    // would consume the very end this test is about.
    EXPECT_TRUE(Down('9', Mods()).consume);
    EXPECT_FALSE(BeginHotkeyCapture(0, kNowMs));
    HotkeyCaptureEvent taken;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(taken));
    EXPECT_TRUE(BeginHotkeyCapture(0, kNowMs));
}

TEST_F(HotkeyCaptureTest, CancelAnswersWhetherACaptureWasRunning) {
    EXPECT_FALSE(CancelHotkeyCapture());  // nothing armed
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_TRUE(CancelHotkeyCapture());
    // The capture is over, so a second cancel is not the one that ended it.
    EXPECT_FALSE(CancelHotkeyCapture());
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Canceled);
}

// A chord the hook already published has to survive the hook's own teardown: the runtime stops the hook before
// it takes the end, so a chord recorded a moment earlier must reach the client as that chord and never as a
// cancel. Both branches of the stop call the same statement, and only the joined one can drop a table a hook
// thread left behind: that branch cannot be reached from here, because this suite installs no WH_KEYBOARD_LL
// hook and so has no thread to join (see HookIsInactiveUntilStarted), which is why its ordering is pinned on the
// source by TheShutdownDropsTheKeyTableOnlyAfterTheJoin.
TEST_F(HotkeyCaptureTest, APublishedEndSurvivesTheHookTeardown) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    ASSERT_TRUE(Down(VK_F10, Mods(true)).consume);
    StopHotkeyInputHook();  // a stop without a hook thread ends the capture here
    HotkeyCaptureEvent survived;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(survived));
    EXPECT_EQ(survived.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(survived.vkey, VK_F10);
    EXPECT_TRUE(survived.modifiers.ctrl);
}

// The defect this mode exists against: the chord being recorded must not reach a configured hotkey.
// The hook consults the capture before the matcher, so the matcher never sees the key.
TEST_F(HotkeyCaptureTest, AConfiguredHotkeyCannotFireFromTheChordBeingRecorded) {
    AppConfig config;
    config.hotkeyStartStop = {'9', true, false, false, false};
    HotkeyOwnership ownership;
    ownership.record = true;
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, ownership, bindings, kMaxHotkeyBindings);
    ASSERT_EQ(count, 1u);

    HotkeyMatcher matcher;
    // Unarmed, this press is the recording hotkey and the matcher consumes it.
    EXPECT_EQ(matcher.Observe(bindings, count, '9', HotkeyKeyAction::KeyDown, Mods(true)).id, HOTKEY_ID_RECORD);

    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    HotkeyMatcher untouched;
    const HotkeyCaptureKey consumed = Down('9', Mods(true));
    EXPECT_TRUE(consumed.consume);
    // The hook returns before the matcher for a consumed key, so nothing can fire from it; the same
    // press would fire had the capture not consumed it.
    EXPECT_EQ(untouched.Observe(bindings, count, '9', HotkeyKeyAction::KeyDown, Mods(true)).id, HOTKEY_ID_RECORD);
    // The press recorded the chord instead of starting a recording.
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(event.vkey, '9');
}

TEST_F(HotkeyCaptureTest, TheReleaseOfAConsumedKeyIsConsumedToo) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    Capture('9', Mods(true));

    // The application never sees half a keystroke: the release of the key the capture consumed follows it.
    const HotkeyCaptureKey release = Up('9');
    EXPECT_TRUE(release.consume);
    EXPECT_FALSE(Up('9').consume);
    // A key the capture never saw stays with the application.
    EXPECT_FALSE(Up('8').consume);
}

// A key the user was already holding when the capture armed was never the capture's: its press reached the
// application before the capture began, so its release has to reach that application as well.
TEST_F(HotkeyCaptureTest, AKeyHeldBeforeTheCaptureKeepsItsRelease) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    // Ctrl went down before the capture, so this capture consumed no press of it.
    EXPECT_FALSE(Up(VK_LCONTROL, Mods(true)).consume);
    // The chord is still the whole physical combination, and its own release stays with the capture.
    const HotkeyCaptureEvent event = Capture(VK_F10, Mods(true));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_TRUE(Up(VK_F10).consume);
}

// The defect this pins: while a capture runs it consumes the modifier press itself, so Windows never updates the
// asynchronous key state for Ctrl and the recorded chord used to lose every modifier ("7" instead of "CTRL+7").
TEST_F(HotkeyCaptureTest, TheCapturedChordKeepsModifiersTheCaptureConsumed) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    HotkeyModifierTracker tracker;
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LCONTROL);
    const HotkeyCaptureKey control =
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, VK_LCONTROL, tracker.State(), kNowMs, false);
    ASSERT_TRUE(control.consume);
    HotkeyCaptureEvent early;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(early));

    tracker.Observe(HotkeyKeyAction::KeyDown, '7');
    const HotkeyCaptureKey digit =
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, '7', tracker.State(), kNowMs, false);
    ASSERT_TRUE(digit.consume);
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    ASSERT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(event.vkey, '7');
    ExpectModifiers(event.modifiers, true, false, false, false);

    const std::string text = ComboText(event.vkey, event.modifiers);
    EXPECT_EQ(text, "CTRL+7");
    const AppConfig::HotkeyConfig parsed = ParseHotkey(text);
    EXPECT_EQ(parsed.vkey, '7');
    EXPECT_TRUE(parsed.ctrl);
    EXPECT_FALSE(parsed.shift);
    EXPECT_FALSE(parsed.alt);
    EXPECT_FALSE(parsed.win);
}

// On a layout such as German, AltGr arrives as a synthetic left Ctrl held with right Alt. The chord has to carry both
// modifiers so the configured hotkey is the one Windows will see when the same keys are pressed again.
TEST_F(HotkeyCaptureTest, AnAltGrChordIsTheCtrlAltCombinationWindowsDelivers) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    HotkeyModifierTracker tracker;
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LCONTROL);
    ASSERT_TRUE(ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, VK_LCONTROL, tracker.State(), kNowMs, false)
                    .consume);
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_RMENU);
    ASSERT_TRUE(
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, VK_RMENU, tracker.State(), kNowMs, false).consume);
    tracker.Observe(HotkeyKeyAction::KeyDown, '5');
    ASSERT_TRUE(ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, '5', tracker.State(), kNowMs, false).consume);

    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    ASSERT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(event.vkey, '5');
    ExpectModifiers(event.modifiers, true, false, true, false);

    const std::string text = ComboText(event.vkey, event.modifiers);
    EXPECT_EQ(text, "CTRL+ALT+5");
    const AppConfig::HotkeyConfig parsed = ParseHotkey(text);
    EXPECT_EQ(parsed.vkey, '5');
    EXPECT_TRUE(parsed.ctrl);
    EXPECT_FALSE(parsed.shift);
    EXPECT_TRUE(parsed.alt);
    EXPECT_FALSE(parsed.win);
}

// A modifier the capture consumed still belongs to the tracker: the user may keep holding it and press a configured
// hotkey right after the capture ends. It must match the same way the asynchronous state would have.
TEST_F(HotkeyCaptureTest, AModifierConsumedByACaptureStillMatchesTheNextHotkey) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    HotkeyModifierTracker tracker;
    tracker.Observe(HotkeyKeyAction::KeyDown, VK_LCONTROL);
    ASSERT_TRUE(ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, VK_LCONTROL, tracker.State(), kNowMs, false)
                    .consume);
    tracker.Observe(HotkeyKeyAction::KeyDown, '7');
    ASSERT_TRUE(ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, '7', tracker.State(), kNowMs, false).consume);
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    ASSERT_EQ(event.end, HotkeyCaptureEnd::Captured);
    // The user has still not let Ctrl go; the digit's release is consumed by the capture.
    tracker.Observe(HotkeyKeyAction::KeyUp, '7');
    ExpectModifiers(tracker.State(), true, false, false, false);

    AppConfig config;
    config.hotkeyStartStop = {'9', true, false, false, false};
    HotkeyOwnership ownership;
    ownership.record = true;
    HotkeyBinding bindings[kMaxHotkeyBindings] = {};
    const size_t count = BuildHotkeyBindings(config, ownership, bindings, kMaxHotkeyBindings);
    ASSERT_EQ(count, 1u);

    HotkeyMatcher matcher;
    tracker.Observe(HotkeyKeyAction::KeyDown, '9');
    const HotkeyMatchResult match =
        matcher.Observe(bindings, count, '9', HotkeyKeyAction::KeyDown, tracker.State());
    EXPECT_EQ(match.id, HOTKEY_ID_RECORD);
    EXPECT_TRUE(match.swallow);
}

// The modifier of a recorded chord is still held when the capture ends, and Windows reports it as up because the capture
// consumed its press. Its release belongs to that press, so the application must not receive it alone.
TEST_F(HotkeyCaptureTest, TheReleaseOfAChordsModifierIsConsumedAfterTheCaptureEnded) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    ASSERT_TRUE(Down(VK_LCONTROL, Mods(true)).consume);
    EXPECT_EQ(Capture('7', Mods(true)).end, HotkeyCaptureEnd::Captured);
    EXPECT_TRUE(Up('7').consume);
    EXPECT_TRUE(Up(VK_LCONTROL).consume);
    EXPECT_FALSE(Up(VK_LCONTROL).consume);
}

// Once the application receives a press of a key, the release is its own, whatever a capture consumed before: an
// auto-repeat of a key still held when the capture ended, or a later press after a release the hook never saw.
TEST_F(HotkeyCaptureTest, APressTheApplicationReceivesTakesItsReleaseAlong) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_EQ(Capture('7', Mods(true)).end, HotkeyCaptureEnd::Captured);
    EXPECT_FALSE(Down('7').consume);
    EXPECT_FALSE(Up('7').consume) << "the application would keep the key down";
}

// A release that arrives as the deadline fires still answers for the press this capture consumed, and it must leave no
// entry behind: the next release of that key, with no capture running, belongs to the application again.
TEST_F(HotkeyCaptureTest, AReleaseAfterTheDeadlinePairsItsPressAndLeavesNoEntry) {
    ASSERT_TRUE(BeginHotkeyCapture(50, kNowMs));
    ASSERT_TRUE(Down(VK_LCONTROL, Mods(true)).consume);
    // The release lands on the deadline itself, so the capture is still the armed one and already out of time.
    const HotkeyCaptureKey release =
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyUp, VK_LCONTROL, Mods(), kNowMs + 50, false);
    EXPECT_TRUE(release.consume);
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::TimedOut);
    // Nothing is left to swallow the next release of that key.
    EXPECT_FALSE(Up(VK_LCONTROL).consume);
}

// The same rule at the other end of a keystroke: a press the system already passed on was delivered to the
// application, so the capture may not book it. Booking it withholds that key's release - the modifier that stays down
// until the user taps it again - and lets a chord be built from a press the application already acted on. One verdict,
// three consequences: no consume, no entry, no end.
TEST_F(HotkeyCaptureTest, APressPastTheSystemTimeoutIsNotBookedAndBuildsNoChord) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    const HotkeyCaptureKey press = ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, '9', Mods(true), kNowMs, true);
    EXPECT_FALSE(press.consume) << "the application already has this press";
    HotkeyCaptureEvent none;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(none)) << "a press the application acted on cannot build a chord";
    EXPECT_TRUE(IsHotkeyCaptureArmed());

    // No entry was left, so the release of that very key reaches the application while the capture still runs...
    EXPECT_FALSE(Up('9').consume);
    // ...and a key whose press the capture did consume still takes its own release with it.
    const HotkeyCaptureEvent event = Capture(VK_F10, Mods(true));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Captured);
    EXPECT_EQ(event.vkey, VK_F10);
    EXPECT_TRUE(Up(VK_F10).consume);
}

// A release the system already passed on is not the capture's to withhold either: the entry it clears - that key is up
// again - must not turn into a consume of a key the application is already receiving.
TEST_F(HotkeyCaptureTest, AReleasePastTheSystemTimeoutClearsItsEntryWithoutConsuming) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    ASSERT_TRUE(Down(VK_LSHIFT, Mods(false, true)).consume);
    const HotkeyCaptureKey release = ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyUp, VK_LSHIFT, Mods(), kNowMs, true);
    EXPECT_FALSE(release.consume);
    EXPECT_FALSE(Up(VK_LSHIFT).consume) << "the entry is gone, so the next release stays with the application";
}

TEST_F(HotkeyCaptureTest, AnUnspellableKeyKeepsTheCaptureWaiting) {
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    const HotkeyCaptureKey media = Down(VK_MEDIA_PLAY_PAUSE);
    EXPECT_TRUE(media.consume);
    HotkeyCaptureEvent early;
    EXPECT_FALSE(TakeHotkeyCaptureEnd(early));
    EXPECT_TRUE(IsHotkeyCaptureArmed());
    EXPECT_EQ(Capture('K', Mods(true)).end, HotkeyCaptureEnd::Captured);
}

// The matcher never sees the keys of a capture, so a key held when it began and released during it
// would leave the next press looking like auto-repeat. The first key afterwards starts it over.
TEST_F(HotkeyCaptureTest, TheMatcherIsResetOnceAfterACapture) {
    EXPECT_FALSE(Down('9', Mods(true)).resetMatcher);  // no capture ran, so nothing is stale
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    EXPECT_TRUE(Down(VK_LSHIFT).consume);
    ASSERT_TRUE(CancelHotkeyCapture());
    HotkeyCaptureEvent event;
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
    EXPECT_EQ(event.end, HotkeyCaptureEnd::Canceled);

    const HotkeyCaptureKey first = Down('A');
    EXPECT_FALSE(first.consume);
    EXPECT_TRUE(first.resetMatcher) << "the keys of the capture never reached the matcher";
    EXPECT_FALSE(Down('B').resetMatcher) << "the matcher starts over once, not on every key";

    // A capture that ends on a key resets it in that same event.
    ASSERT_TRUE(BeginHotkeyCapture(0, kNowMs));
    const HotkeyCaptureKey ending = Down('9', Mods(true));
    EXPECT_TRUE(ending.consume);
    EXPECT_TRUE(ending.resetMatcher);
    ASSERT_TRUE(TakeHotkeyCaptureEnd(event));
}

// The one place a second hook could appear: the callback has to consult the capture before it looks
// at the bindings or the matcher, or a configured hotkey would fire from the chord being recorded.
TEST(HotkeyCaptureWiringTest, TheHookConsultsTheCaptureBeforeTheHotkeyMatcher) {
    const std::string source =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "runtime/desktop/hotkey_input_hook.cpp");
    ASSERT_FALSE(source.empty());
    const size_t capture = source.find("ObserveHotkeyCaptureKey(");
    const size_t matcher = source.find("g_HotkeyHook.matcher.Observe(");
    ASSERT_NE(capture, std::string::npos);
    ASSERT_NE(matcher, std::string::npos);
    EXPECT_LT(capture, matcher);
    // Every key of a capture is consumed, and a late one cannot be taken back.
    EXPECT_NE(source.find("if (capture.consume)\n        return !pastTimeout;"), std::string::npos);
    // Two low-level hooks would answer one press twice; the capture is a mode of the one hook.
    size_t hooks = 0;
    for (size_t at = source.find("SetWindowsHookExW(WH_KEYBOARD_LL"); at != std::string::npos;
         at = source.find("SetWindowsHookExW(WH_KEYBOARD_LL", at + 1))
        ++hooks;
    EXPECT_EQ(hooks, 2u) << "install and re-arm only; the capture installs no hook of its own";
}

// The bug this pins: a chord captured while the hook consumes its modifier press used to lose that modifier because
// the callback asked GetAsyncKeyState, which Windows has not updated yet (and never updates for a consumed key). The
// hook has to bring its tracked state up to date and apply the event itself before a chord is built.
TEST(HotkeyCaptureWiringTest, TheHookBuildsChordsFromTrackedModifierEventsNotGetAsyncKeyState) {
    const std::string source =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "runtime/desktop/hotkey_input_hook.cpp");
    ASSERT_FALSE(source.empty());
    const size_t callback = source.find("bool HandleKeyEvent(");
    ASSERT_NE(callback, std::string::npos);
    const size_t bodyEnd = source.find("\n}\n", callback);
    ASSERT_NE(bodyEnd, std::string::npos);
    const std::string body = source.substr(callback, bodyEnd - callback);
    const size_t sync = body.find("SyncHeldModifiers();");
    const size_t observe = body.find("g_HotkeyHook.modifiers.Observe(action, vkey)");
    const size_t capture = body.find("ObserveHotkeyCaptureKey(action, vkey, modifiers,");
    const size_t matcher = body.find("g_HotkeyHook.matcher.Observe(");
    ASSERT_NE(sync, std::string::npos);
    ASSERT_NE(observe, std::string::npos);
    ASSERT_NE(capture, std::string::npos);
    ASSERT_NE(matcher, std::string::npos);
    EXPECT_LT(sync, observe) << "the event itself comes on top of the system state";
    EXPECT_LT(observe, capture) << "the chord includes the event itself before it is recorded";
    EXPECT_LT(observe, matcher);
    EXPECT_EQ(body.find("GetAsyncKeyState("), std::string::npos)
        << "the callback runs before Windows updates the asynchronous key state";
}

// Both branches of the stop end a capture no hook thread is left to release, and only the joined one can drop a
// table that thread was still using. A unit test installs no hook, so the ordering of that branch is pinned on the
// source: the join comes first, and an end the hook published before the stop is not dropped, because it is the
// answer to a begin the engine accepted.
TEST(HotkeyCaptureWiringTest, TheShutdownDropsTheKeyTableOnlyAfterTheJoin) {
    const std::string source =
        ce::test_source::ReadLogicalSource(std::filesystem::current_path() / "runtime/desktop/hotkey_input_hook.cpp");
    ASSERT_FALSE(source.empty());
    const size_t stop = source.find("void StopHotkeyInputHook() {");
    ASSERT_NE(stop, std::string::npos);
    const size_t bodyEnd = source.find("\n}\n", stop);
    ASSERT_NE(bodyEnd, std::string::npos);
    const std::string body = source.substr(stop, bodyEnd - stop);
    const size_t join = body.find("thread.join();");
    const size_t cleared = body.rfind("ClearHotkeyCaptureInput();");
    ASSERT_NE(join, std::string::npos);
    ASSERT_NE(cleared, std::string::npos);
    EXPECT_LT(join, cleared) << "the table is dropped only once the hook thread can no longer use it";
    EXPECT_EQ(body.find("end.store(0"), std::string::npos) << "a published end stays for the engine to take";
}

}  // namespace
