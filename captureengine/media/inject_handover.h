#pragma once

#include <atomic>
#include <cstdint>

// Whether a recording is made of the game's own frames or of the screen capture that stands by for it. The first frame
// decides, as the file and the encoder are made for it, and two threads can have that frame at the same time: the inject
// thread one of the game, the session's loop one of the screen. A game's frame whose colours cannot be known does not
// decide while the screen capture, which has the right ones, can still take over.
class InjectHandover {
public:
    enum class Take : uint8_t {
        kRecord,
        kHold,    // not recorded, and not counted as the game's first frame
        kRefuse,  // the screen capture has taken over
    };

    // A recording begins, or none does. `screenCanFollow`: the screen capture may take over from the game.
    void Begin(bool screenCanFollow) {
        state_.store(screenCanFollow ? State::kWaiting : State::kOpen, std::memory_order_release);
    }

    // For each frame of the game, before it is recorded.
    Take Offer(bool colorsUnknown) {
        State state = state_.load(std::memory_order_acquire);
        for (;;) {
            if (state == State::kGame)
                return Take::kRecord;
            if (state == State::kScreen)
                return Take::kRefuse;
            const bool hold = colorsUnknown && state != State::kOpen;
            if (hold && state == State::kHeld)
                return Take::kHold;
            if (state_.compare_exchange_weak(state, hold ? State::kHeld : State::kGame, std::memory_order_acq_rel))
                return hold ? Take::kHold : Take::kRecord;
        }
    }

    // The screen capture has its first frame. False: the game's was earlier, and the recording stays with the game.
    bool ClaimForScreen() {
        State state = state_.load(std::memory_order_acquire);
        while (state != State::kGame && state != State::kScreen) {
            if (state_.compare_exchange_weak(state, State::kScreen, std::memory_order_acq_rel))
                return true;
        }
        return state == State::kScreen;
    }

    // The screen capture cannot take over: from now on the game's frames are recorded as they are.
    void StopWaiting() {
        State state = state_.load(std::memory_order_acquire);
        while ((state == State::kWaiting || state == State::kHeld) &&
               !state_.compare_exchange_weak(state, State::kOpen, std::memory_order_acq_rel)) {
        }
    }

    // Neither has decided, and the screen capture still can.
    bool Waits() const {
        const State state = state_.load(std::memory_order_acquire);
        return state == State::kWaiting || state == State::kHeld;
    }
    // Frames of the game arrive and are held back.
    bool Holds() const {
        return state_.load(std::memory_order_acquire) == State::kHeld;
    }
    bool GameDelivers() const {
        return state_.load(std::memory_order_acquire) == State::kGame;
    }
    bool ScreenDelivers() const {
        return state_.load(std::memory_order_acquire) == State::kScreen;
    }

private:
    enum class State : uint8_t { kOpen, kWaiting, kHeld, kGame, kScreen };
    std::atomic<State> state_{State::kOpen};
};
