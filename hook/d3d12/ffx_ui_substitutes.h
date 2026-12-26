#pragma once

// CE's own UI textures, which AMD's FSR frame generation gets in place of a game's 1x1 placeholder.
//
// Without AMD's copy of the UI resource AMD reads the registered texture while it composes, so CE alternates two: frame
// N's outputs read one while the prework draws frame N+1 into the other. With the copy only the first is used.
//
// A texture is only used again for a registration that names the state it was created in. Each one keeps its own: with
// one state for both, a game that changed it got the other, older texture back as if it were in the new state, and the
// first barrier on it named a wrong StateBefore, which can remove the device.
//
// Used under dx12_hook_g_FFXUiCompositeMutex. A template so that tests need no device.

#include <cstdint>

namespace ce::ffx_ui {

template <typename Resource, typename State>
class SubstituteTextures {
public:
    // The slot the next registration draws into.
    uint32_t TakeSlot(bool amdCopiesTheUi) {
        const uint32_t slot = amdCopiesTheUi ? 0 : next_;
        next_ = amdCopiesTheUi ? 0 : slot ^ 1u;
        return slot;
    }

    // The texture of a slot if it was created in `initialState`, otherwise null. No reference is added.
    Resource* Find(uint32_t slot, State initialState) const {
        const Slot& entry = slots_[slot & 1u];
        return entry.texture && entry.initialState == initialState ? entry.texture : nullptr;
    }

    // AMD accepted `texture`: it is the slot's now, and the registered one.
    void Commit(uint32_t slot, Resource* texture, State initialState) {
        Slot& entry = slots_[slot & 1u];
        if (entry.texture != texture) {
            texture->AddRef();
            if (entry.texture)
                entry.texture->Release();
            entry.texture = texture;
        }
        entry.initialState = initialState;
        registered_ = texture;
    }

    // Whether `texture` is the one registered last.
    bool IsRegistered(const Resource* texture) const {
        return texture && texture == registered_;
    }

    void Release() {
        for (Slot& entry : slots_) {
            if (entry.texture)
                entry.texture->Release();
            entry = {};
        }
        registered_ = nullptr;
        next_ = 0;
    }

private:
    struct Slot {
        Resource* texture = nullptr;  // holds a reference
        State initialState{};
    };
    Slot slots_[2];
    Resource* registered_ = nullptr;  // one of the two
    uint32_t next_ = 0;
};

}  // namespace ce::ffx_ui
