#pragma once

#include <cstdint>

namespace CustomOverlay {

// One D3D12 overlay draw as the backend recorded it: what has to be taken back when the command list carrying it is
// dropped instead of submitted (DX12Backend::AbandonDraw). Pointers are identities, never called
// through.
struct DX12DrawRecord {
    const void* backend = nullptr;
    const void* commandList = nullptr;  // null: nothing was drawn
    int inlineSlot = -1;  // upload slot released by a GPU marker in that list
    uint32_t inlineGuard = 0;
    bool uploadedFont = false;
};

}  // namespace CustomOverlay
