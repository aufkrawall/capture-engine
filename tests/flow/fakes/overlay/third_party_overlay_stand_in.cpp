// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A module named like a third-party overlay's hook (RivaTuner's RTSSHooks64.dll). Loaded alone it does nothing: the
// loader reports its load to the flow hook, which must report the overlay by name at the end of the scenario.
#include <windows.h>

#include <d3d12.h>

// The overlay's own submission, called from this module's code the way RTSS submits its OSD inside Present: the
// immediate caller CE's ExecuteCommandLists detour sees is this module (FlowQueueDispatch).
extern "C" __declspec(dllexport) __attribute__((noinline, disable_tail_calls)) void CEFakeOverlay_SubmitOwnList(
    ID3D12CommandQueue* queue, ID3D12CommandList* list) {
    if (queue && list)
        queue->ExecuteCommandLists(1, &list);
}

BOOL WINAPI DllMain(HINSTANCE /*module*/, DWORD /*reason*/, LPVOID /*reserved*/) {
    return TRUE;
}
