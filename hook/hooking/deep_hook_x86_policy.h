#pragma once

// x86 deep hook: the byte-level rules, kept free of Windows calls so they are
// unit-tested on any host.
//
// A deep hook patches a function body past the bytes a foreign overlay owns at
// its entry, so the foreign chain keeps calling through and CE runs below it.
// On x86 those entry bytes are the hot-patch prologue every system DLL starts
// with (`mov edi,edi; push ebp; mov ebp,esp`): Steam and the other x86 hookers
// replace exactly these five bytes with `jmp rel32`, and their trampolines
// re-run them and continue at +5.
//
// When the patch at the resume offset runs, the prologue before it has already
// executed (in the function or in a foreign trampoline). With a frame pointer
// set up, `mov esp,ebp; pop ebp` restores the exact entry state whatever the
// prologue did to esp afterwards (alignment, locals, pushes of registers that
// still hold their values), so CE's detour is entered as if called directly.
//
// Invariant for every accepted shape: no PC-relative control transfer (E8/E9/
// short branch) inside [0, prologLength). Such an instruction would run twice -
// once on the way to the patch, once when the trampoline re-runs the prologue -
// and the verbatim prologue copy into the trampoline would need a rel32 fixup.
// The strict validators below keep that invariant; the one accepted shape with a
// stack effect but no frame pointer is documented at TryAnalyzeProlog.
//
// Return-site invariant (review round 4) for kPushImm32MovEax: the observed
// function's `call rel32` at the resume offset calls a helper that returns to the
// instruction right after the call. A thread suspended inside that helper has its
// IP outside any patch range, so ThreadQuiescence::IsRangeSafe passes it, and it
// resumes by returning to that return site. The patch must therefore never cover
// the return site: for this kind the inline patch is ONLY the five-byte call
// replaced by a bare `jmp rel32` to an out-of-line stub (BuildStub), and
// IsDisplacedRangeStubSafe refuses any displaced range that is not exactly that
// call. The stub applies the stack undo out of line, so the detour entry contract
// is unchanged. Frame-pointer kinds keep the inline undo + jump layout
// byte-for-byte.

#include <cstdint>
#include <cstring>

namespace ce::deep_hook_x86 {

struct PrologUndo {
    enum class Kind {
        kFramePointer,    // push ebp; mov ebp,esp (+ esp bookkeeping): undo via ebp
        kPushImm32MovEax, // push imm32; mov eax,imm32: undo via `add esp,4`
    };
    Kind kind = Kind::kFramePointer;
    bool framePointerOnly = false;  // kFramePointer only: resume directly after `mov ebp,esp`: esp == ebp, `pop ebp` suffices
};

// [0, prologLength) must be: optional `mov edi,edi` (8B FF), `push ebp` (55),
// `mov ebp,esp` (8B EC or 89 E5), then only instructions that touch esp or
// push without changing ebp: and/sub esp imm8/imm32, push reg, push imm8/imm32.
// False for anything else; the caller then keeps its non-deep fallback.
inline bool TryAnalyzeProlog(const unsigned char* bytes, int prologLength, PrologUndo* out) {
    if (!bytes || prologLength <= 0) {
        return false;
    }
    // Narrow addition (review round 3): dxgi!IDXGISwapChain::SetFullscreenState x86 on this
    // machine (CDB: slot 10 at dxgi+0x2FD30) opens with `push imm32; mov eax,imm32`
    // (68 C0 02 00 00 / B8 ..) and then `call rel32` - no frame pointer, so the rule below
    // refuses it and, with an overlay loaded, no native hook installs at all. Accept EXACTLY
    // the ten-byte analyzed shape `68 imm32 B8 imm32` and nothing else new: prologLength must
    // be 10, byte 0 the push-imm32 opcode, byte 5 the mov-eax opcode (the immediates are
    // function data). Any other content - in particular an E8/E9 inside the analyzed range -
    // keeps the strict refusal: an in-range control transfer would execute twice (once on the
    // way to the patch, once when the trampoline re-runs the prologue) and would need a rel32
    // fixup in the verbatim prologue copy. The call rel32 that follows at +10 lands in the
    // DISPLACED range, where the existing GetRipRelativeDispOffset + Rel32 fixup relocates it
    // (PC-relative on x86 too), so requirement (b) is met by the shared relocation path.
    // Stack effect of the accepted shape: `push imm32` does esp -= 4, `mov eax,imm32` none;
    // the patch undoes exactly that with `add esp,4` (BuildPatch), restoring esp to the
    // caller's return address. EAX is volatile in the x86 convention, so clobbering it before
    // the detour entry is safe.
    if (prologLength == 10 && bytes[0] == 0x68 && bytes[5] == 0xB8) {
        if (out) {
            out->kind = PrologUndo::Kind::kPushImm32MovEax;
            out->framePointerOnly = false;
        }
        return true;
    }
    int pos = 0;
    if (pos + 1 < prologLength && bytes[pos] == 0x8B && bytes[pos + 1] == 0xFF) {
        pos += 2;
    }
    if (pos >= prologLength || bytes[pos] != 0x55) {
        return false;
    }
    ++pos;
    if (pos + 2 > prologLength) {
        return false;
    }
    const bool movEbpEsp = (bytes[pos] == 0x8B && bytes[pos + 1] == 0xEC) || (bytes[pos] == 0x89 && bytes[pos + 1] == 0xE5);
    if (!movEbpEsp) {
        return false;
    }
    pos += 2;
    const int frameEnd = pos;
    while (pos < prologLength) {
        const unsigned char b = bytes[pos];
        if (b >= 0x50 && b <= 0x57) {  // push r32
            pos += 1;
        } else if (b == 0x6A && pos + 2 <= prologLength) {  // push imm8
            pos += 2;
        } else if (b == 0x68 && pos + 5 <= prologLength) {  // push imm32
            pos += 5;
        } else if (b == 0x83 && pos + 3 <= prologLength && (bytes[pos + 1] == 0xE4 || bytes[pos + 1] == 0xEC)) {
            pos += 3;  // and esp,imm8 / sub esp,imm8
        } else if (b == 0x81 && pos + 6 <= prologLength && (bytes[pos + 1] == 0xE4 || bytes[pos + 1] == 0xEC)) {
            pos += 6;  // and esp,imm32 / sub esp,imm32
        } else {
            return false;
        }
    }
    if (pos != prologLength) {
        return false;
    }
    if (out) {
        out->kind = PrologUndo::Kind::kFramePointer;
        out->framePointerOnly = frameEnd == prologLength;
    }
    return true;
}

// The patch written at the resume offset: the prologue undo, then `jmp rel32`
// to the detour, padded with NOP up to `displaceSize`. For kPushImm32MovEax the
// undo lives in the out-of-line stub instead, so the inline patch is ONLY the
// five-byte `jmp rel32` to the stub and `jumpTargetAddress` is the stub address
// (for frame-pointer kinds it is the detour address, as before).
inline int PatchUndoSize(const PrologUndo& undo) {
    if (undo.kind == PrologUndo::Kind::kPushImm32MovEax) {
        return 0;  // undo lives in the out-of-line stub (BuildStub)
    }
    return undo.framePointerOnly ? 1 : 3;
}

inline int PatchSize(const PrologUndo& undo) {
    return PatchUndoSize(undo) + 5;
}

// rel32 wraps modulo 2^32 on x86, so every target is reachable.
inline uint32_t Rel32(uint32_t instructionEnd, uint32_t target) {
    return target - instructionEnd;
}

// False when `displaceSize` cannot hold the patch or exceeds `capacity`.
inline bool BuildPatch(const PrologUndo& undo, uint32_t patchAddress, uint32_t jumpTargetAddress, int displaceSize,
                       unsigned char* out, int capacity) {
    if (!out || displaceSize < PatchSize(undo) || displaceSize > capacity) {
        return false;
    }
    int pos = 0;
    if (undo.kind == PrologUndo::Kind::kPushImm32MovEax) {
        // No inline undo: the patch is only the jump to the out-of-line stub, so
        // the displaced range is exactly the five-byte call and the helper's
        // return site right after it is never overwritten.
    } else {
        if (!undo.framePointerOnly) {
            out[pos++] = 0x8B;  // mov esp,ebp
            out[pos++] = 0xE5;
        }
        out[pos++] = 0x5D;  // pop ebp
    }
    out[pos++] = 0xE9;  // jmp rel32
    const uint32_t rel = Rel32(patchAddress + static_cast<uint32_t>(pos) + 4u, jumpTargetAddress);
    std::memcpy(out + pos, &rel, sizeof(rel));
    pos += 4;
    while (pos < displaceSize) {
        out[pos++] = 0x90;
    }
    return true;
}

// Out-of-line stack-undo stub for kPushImm32MovEax (no stub for other kinds).
// Reached by the entry patch's bare `jmp rel32` at the resume offset: a jmp
// pushes nothing, so on stub entry esp still points at the pushed imm32 slot
// with the caller's return address at +4 (every flow reaching the resume offset
// has executed [0, resumeOffset) - original flow, foreign trampolines, bypass
// trampolines). `add esp,4` restores the exact entry state, then `jmp rel32`
// enters the detour as if called directly.
inline int StubSize(const PrologUndo& undo) {
    return undo.kind == PrologUndo::Kind::kPushImm32MovEax ? 8 : 0;  // add esp,4 (3) + jmp rel32 (5)
}

inline bool BuildStub(const PrologUndo& undo, uint32_t stubAddress, uint32_t detourAddress, unsigned char* out,
                      int capacity) {
    if (undo.kind != PrologUndo::Kind::kPushImm32MovEax || !out || capacity < StubSize(undo)) {
        return false;
    }
    out[0] = 0x83;  // add esp, imm8
    out[1] = 0xC4;
    out[2] = 0x04;
    out[3] = 0xE9;  // jmp rel32
    const uint32_t rel = Rel32(stubAddress + 8u, detourAddress);  // jmp at +3 ends at +8
    std::memcpy(out + 4, &rel, sizeof(rel));
    return true;
}

// Return-site gate for the out-of-line stub layout: only kPushImm32MovEax needs
// it, and only when the displaced range is exactly the five-byte near call
// (E8 rel32) at the resume offset - then the patch covers [resume, resume+5)
// and the helper's return site at resume+5 is never overwritten. Any other
// displaced shape (indirect call, shorter instruction plus more) keeps the
// strict refusal and the caller's fallback. Frame-pointer kinds need no stub
// and are never gated here.
inline bool IsDisplacedRangeStubSafe(const PrologUndo& undo, const unsigned char* resumeCode, int displaceSize) {
    if (undo.kind != PrologUndo::Kind::kPushImm32MovEax) {
        return true;
    }
    return resumeCode && displaceSize == 5 && resumeCode[0] == 0xE8;
}

}  // namespace ce::deep_hook_x86
