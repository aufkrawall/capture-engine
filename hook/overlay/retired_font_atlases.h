#pragma once

#include <bitset>
#include <cstddef>
#include <utility>
#include <vector>

namespace CustomOverlay {

// Font atlases a live reload replaced while the GPU may still sample them, for the explicit-API backends.
//
// A backend draws from a ring of upload slots and takes a slot again only once the GPU is done with that slot's
// previous draw, because it overwrites the slot's vertices. The same proof covers the atlas that draw sampled. So an
// atlas waits for the slots whose newest draw used it, and is released when each of them was taken again or proved
// finished: no wait on any queue, and nothing is kept until shutdown.
//
// Not synchronized: the backend's render thread owns it, like the slots.
template <typename Atlas, std::size_t SlotCount>
class RetiredFontAtlases {
public:
    // A draw sampling the current atlas was recorded from `slot`, whose previous draw the GPU has finished.
    // `isFinished(slot)` may prove the newest draw of other slots finished, which releases an atlas although a route
    // change left one of its slots unused; false means "not proved". `release(atlas)` frees the GPU objects.
    template <typename IsFinished, typename Release>
    void NoteDraw(std::size_t slot, IsFinished&& isFinished, Release&& release) {
        usedByCurrent_.set(slot);
        uploadedOutsideDraw_ = false;
        for (std::size_t i = 0; i < retired_.size();) {
            Retired& entry = retired_[i];
            entry.waitingFor.reset(slot);
            for (std::size_t other = 0; other < SlotCount && entry.waitingFor.any(); ++other) {
                if (entry.waitingFor.test(other) && isFinished(other))
                    entry.waitingFor.reset(other);
            }
            if (entry.waitingFor.any() || entry.keepUntilShutdown) {
                ++i;
                continue;
            }
            release(entry.atlas);
            retired_.erase(retired_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    // The current atlas' upload was recorded on a command list that carries no draw of this ring. A later draw samples
    // the atlas and so runs after the upload; an atlas replaced before any such draw has nothing that proves it idle.
    void NoteUploadOutsideDraw() {
        uploadedOutsideDraw_ = true;
    }

    // `atlas` was the current one until now. By value: the atlas records are trivially copyable, so an rvalue
    // reference would only invite `std::move` calls that move nothing.
    void Retire(Atlas atlas) {
        retired_.push_back(Retired{std::move(atlas), usedByCurrent_, uploadedOutsideDraw_});
        usedByCurrent_.reset();
        uploadedOutsideDraw_ = false;
    }

    // The GPU is idle, or the process is ending.
    template <typename Release>
    void ReleaseAll(Release&& release) {
        for (Retired& entry : retired_)
            release(entry.atlas);
        retired_.clear();
        usedByCurrent_.reset();
        uploadedOutsideDraw_ = false;
    }

    std::size_t Count() const {
        return retired_.size();
    }

private:
    struct Retired {
        Atlas atlas;
        std::bitset<SlotCount> waitingFor;
        bool keepUntilShutdown = false;
    };

    std::vector<Retired> retired_;
    std::bitset<SlotCount> usedByCurrent_;
    bool uploadedOutsideDraw_ = false;
};

}  // namespace CustomOverlay
