#pragma once

namespace ce::inline_hook_policy {

inline constexpr int kExternalPrependPatchSize = 5;

inline bool IsPrependChainableEntryJump(unsigned char firstByte, unsigned char secondByte, bool is64Bit) {
    return firstByte == 0xE9 || (is64Bit && firstByte == 0xFF && secondByte == 0x25);
}

// What an install does when the target's entry already starts with a chainable jump.
enum class ForeignEntryPolicy : unsigned char {
    // Claim the entry and chain CE's trampoline to that jump (the default).
    kPrepend,
    // Refuse when the jump is another component's patch, so its bytes stay exactly as that
    // component wrote them. A tool that verifies its own patch (OptiScaler compares the first 8
    // bytes of every slGetPluginFunction it detours) reads CE's rewrite as a freshly loaded image
    // and detours again on top of CE; CE's trampoline still leads into its handler, so the two then
    // call each other until the stack overflows (Talos + OptiScaler, 20261023_173151). Only for
    // callers that reach the same calls through a caller-side route instead.
    kLeaveToOwner,
};

enum class EntryJumpOwner : unsigned char {
    kNoJump,   // the entry is not a chainable jump
    kModule,   // the jump is the module's own code: the live bytes are its image's bytes
    kForeign,  // another component patched the entry
};

// `pristineEntry` holds the module image's bytes for the same address, or nullptr when they could
// not be read. Unreadable bytes cannot prove the jump is the module's own, so it counts as foreign.
inline EntryJumpOwner ClassifyEntryJumpOwner(const unsigned char* liveEntry, const unsigned char* pristineEntry,
                                             bool is64Bit) {
    if (!liveEntry || !IsPrependChainableEntryJump(liveEntry[0], liveEntry[1], is64Bit)) {
        return EntryJumpOwner::kNoJump;
    }
    if (!pristineEntry) {
        return EntryJumpOwner::kForeign;
    }
    const int jumpLength = liveEntry[0] == 0xE9 ? 5 : 6;
    for (int i = 0; i < jumpLength; ++i) {
        if (liveEntry[i] != pristineEntry[i]) {
            return EntryJumpOwner::kForeign;
        }
    }
    return EntryJumpOwner::kModule;
}

inline bool ShouldLeaveEntryToForeignOwner(ForeignEntryPolicy policy, EntryJumpOwner owner) {
    return policy == ForeignEntryPolicy::kLeaveToOwner && owner == EntryJumpOwner::kForeign;
}

inline bool ShouldRestoreOwnedPatch(bool liveBytesMatchInstalledBytes) {
    return liveBytesMatchInstalledBytes;
}

// A prepend over another component's entry jump (ForeignEntryPolicy::kPrepend) makes CE's published
// "original" a trampoline that forwards into that component's code. Those bytes are not CE's and
// leave the process when the component does, so the forward has to be re-decided later: RTSS's
// D3D11On12 overlay entry-patched D3D12Core!ID3D12CommandQueue::ExecuteCommandLists, RTSSHooks64.dll
// unloaded mid-session, and every overlay submit that still went through CE's trampoline jumped into
// the freed range (Strange Brigade DX12, logs/20261201_220607, fault 0xC0000005 at 0x7FFB5BB30178 -
// an address no module owned and MEM_FREE by crash time).
enum class ChainedForwardState : unsigned char {
    kNone,      // CE's install did not chain to a foreign entry
    kLive,      // the chained entry is still the component's executing code
    kOwnerGone, // the chained bytes are gone, or the component replaced CE's prepended entry
};

// Whether a chained foreign forward can still be trusted. `chainedEntryReadable` is the committed,
// executable-memory answer for the foreign entry; `prependedEntryIntact` is whether CE's own five
// prepended bytes are still the live ones. A component that restores the module's own entry bytes
// has unhooked itself, and whatever its handler does afterwards is not a state CE may enter.
inline ChainedForwardState ClassifyChainedForward(bool hasChainedEntry, bool chainedEntryReadable,
                                                 bool prependedEntryIntact) {
    if (!hasChainedEntry) {
        return ChainedForwardState::kNone;
    }
    if (!chainedEntryReadable || !prependedEntryIntact) {
        return ChainedForwardState::kOwnerGone;
    }
    return ChainedForwardState::kLive;
}

// Which pointer a caller on the method's path must use. kChainFreeOriginal is CE's own continuation
// (its bypass trampoline over the pristine image bytes), so the caller reaches the real
// implementation without entering any other component's code. Without one - the trampoline could not
// be built - the chained entry stays the only way to reach the method at all; that keeps the old
// behaviour instead of turning a missing fallback into a call through nullptr.
enum class ChainedForwardChoice : unsigned char {
    kChainedEntry,
    kChainFreeOriginal,
};

inline ChainedForwardChoice ChooseChainedForward(ChainedForwardState state, bool chainFreeOriginalAvailable) {
    return (state == ChainedForwardState::kOwnerGone && chainFreeOriginalAvailable) ? ChainedForwardChoice::kChainFreeOriginal
                                                                                    : ChainedForwardChoice::kChainedEntry;
}

inline const char* ChainedForwardStateName(ChainedForwardState state) {
    switch (state) {
        case ChainedForwardState::kNone: return "no-chain";
        case ChainedForwardState::kLive: return "live";
        case ChainedForwardState::kOwnerGone: return "owner-gone";
    }
    return "unknown";
}

inline bool IsVerifiedExternalHookResumeOffset(int resumeOffset, int externalJumpSize, bool liveBytesMatchDisk) {
    return resumeOffset >= externalJumpSize && liveBytesMatchDisk;
}

inline bool ShouldExtendExternalHookResumeOffset(int firstCandidateOffset, int selectedOffset,
                                                 bool selectedLiveBytesMatchDisk) {
    return selectedLiveBytesMatchDisk && firstCandidateOffset > 0 && selectedOffset > firstCandidateOffset;
}

// Deep-hook prolog analysis.
//
// A deep hook patches the body at `resumeOffset`, past a foreign entry jump, so every
// original instruction in [0, resumeOffset) has already executed when control reaches CE's
// wrapper. The wrapper must be entered with the stack exactly as the caller left it, so the
// patch has to undo whatever those instructions did to RSP. Only shapes with a statically
// known RSP effect are accepted:
//
//   push r64              50+r / REX 50+r            RSP -= 8
//   sub rsp, imm8         48 83 EC ib                RSP -= ib
//   sub rsp, imm32        48 81 EC id                RSP -= id
//   mov [rsp(+disp)], r64 REX.W 89 /r, SIB base=RSP  RSP unchanged (shadow-space save)
//   lea rbp, [rsp+disp]   48 8D 6C 24 ib / 48 8D AC 24 id   RSP unchanged, RBP clobbered
//
// The shadow-space save is what dxgi!CDXGISwapChain::Present opens with, so refusing it
// (as a pushes-only rule does) rules out deep-hooking Present at all. Anything else is
// refused: an unrecognized prolog cannot be undone safely.
//
// The frame-pointer setup clobbers RBP, a callee-saved register, so it is accepted only after
// the prolog pushed the caller's RBP: the undo then reloads RBP from that push slot before it
// releases the stack. dxgi!CreateSwapChainForHwnd sets RBP at +11, so a body hook placed past
// a 14-byte entry span (resume offset 16) needs exactly this shape.
//
//   mov rax, rsp          48 8B C4 / 48 89 E0        RSP unchanged, RAX clobbered
//   mov [rax+disp8], r    (REX) 89 /r, mod=01 rm=RAX RSP unchanged (home-space spill)
//
// dxgi!CDXGISwapChain::ResizeBuffers and ResizeBuffers1 (Windows 10.0.26100.9711) open with
// `mov rax,rsp` and spill r9d/r8d/edx/rcx into the caller's home space through RAX. Refusing
// that shape refused the resize-flag reconciliation body hook, so with any third-party overlay
// loaded `backbuffer_count` withheld its waitable object in every DXGI game (Strange Brigade DX12,
// logs/20261019_014848: `Prolog at ... is not a recognized stack shape`). RAX carries no argument
// in the Windows x64 convention, and the trampoline re-runs `mov rax,rsp` before the code that
// reads it. Accepted only while RAX still equals the entry RSP (before any push/sub), and only
// for stores inside the 32-byte home space [entry RSP + 8, + 0x28).
struct DeepHookPrologUndo {
    int stackDelta = 0;
    bool restoreRbp = false;
    int rbpSlotOffsetFromPrologRsp = 0;  // where the pushed RBP lives, relative to RSP after the prolog
};

// Returns false when a byte sequence is unrecognized or an instruction would run past
// `prologLength`.
inline bool TryAnalyzeDeepHookProlog(const unsigned char* prologBytes, int prologLength, DeepHookPrologUndo* out,
                                     unsigned integerArgumentCount = 4) {
    if (!prologBytes || prologLength < 0) {
        return false;
    }

    int delta = 0;
    int pos = 0;
    int rbpPushDelta = -1;  // stack delta just after `push rbp`
    bool rbpClobbered = false;
    bool raxIsEntryRsp = false;
    while (pos < prologLength) {
        const unsigned char b = prologBytes[pos];

        // CET's indirect-branch landing instruction changes neither arguments nor the stack.
        if (b == 0xF3 && pos + 3 < prologLength && prologBytes[pos + 1] == 0x0F &&
            prologBytes[pos + 2] == 0x1E && prologBytes[pos + 3] == 0xFA) {
            pos += 4;
            continue;
        }

        // mov rax, rsp — only before anything moved RSP, so RAX is the entry RSP
        if (b == 0x48 && pos + 2 < prologLength &&
            ((prologBytes[pos + 1] == 0x8B && prologBytes[pos + 2] == 0xC4) ||
             (prologBytes[pos + 1] == 0x89 && prologBytes[pos + 2] == 0xE0))) {
            if (delta != 0) {
                return false;
            }
            raxIsEntryRsp = true;
            pos += 3;
            continue;
        }

        // mov [rax+disp8], r32/r64 into the home space; an optional REX prefix must not extend the base
        {
            int at = pos;
            bool rexW = false;
            if (b >= 0x40 && b <= 0x4F) {
                if ((b & 0x01u) != 0u) {
                    at = -1;  // REX.B: the base is r8, not RAX
                } else {
                    rexW = (b & 0x08u) != 0u;
                    at = pos + 1;
                }
            }
            if (at >= 0 && at + 2 < prologLength && prologBytes[at] == 0x89 &&
                (prologBytes[at + 1] & 0xC7u) == 0x40u) {  // mod=01, rm=000 (RAX), any reg
                const int dispByte = prologBytes[at + 2];
                const int disp = dispByte >= 0x80 ? dispByte - 0x100 : dispByte;  // disp8 is sign-extended
                const int size = rexW ? 8 : 4;
                if (!raxIsEntryRsp || disp < 8 || disp + size > 0x28) {
                    return false;
                }
                pos = at + 3;
                continue;
            }
        }

        // push r64 (with or without a REX prefix); 55 / 40 55 is push rbp, REX.B 41 55 is push r13
        if (b >= 0x50 && b <= 0x57) {
            delta += 8;
            if (b == 0x55 && rbpPushDelta < 0 && !rbpClobbered) {
                rbpPushDelta = delta;
            }
            pos += 1;
            continue;
        }
        if (b >= 0x40 && b <= 0x4F && pos + 1 < prologLength && prologBytes[pos + 1] >= 0x50 &&
            prologBytes[pos + 1] <= 0x57) {
            delta += 8;
            if (prologBytes[pos + 1] == 0x55 && (b & 0x01u) == 0u && rbpPushDelta < 0 && !rbpClobbered) {
                rbpPushDelta = delta;
            }
            pos += 2;
            continue;
        }

        // lea rbp, [rsp+disp8|disp32] — only once the caller's RBP is on the stack
        if (b == 0x48 && pos + 4 < prologLength && prologBytes[pos + 1] == 0x8D && prologBytes[pos + 3] == 0x24 &&
            (prologBytes[pos + 2] == 0x6C || prologBytes[pos + 2] == 0xAC)) {
            const int instructionLength = prologBytes[pos + 2] == 0x6C ? 5 : 8;
            if (rbpPushDelta < 0 || pos + instructionLength > prologLength) {
                return false;
            }
            rbpClobbered = true;
            pos += instructionLength;
            continue;
        }

        // sub rsp, imm8 / imm32
        if (b == 0x48 && pos + 3 < prologLength && prologBytes[pos + 1] == 0x83 && prologBytes[pos + 2] == 0xEC) {
            const unsigned char imm8 = prologBytes[pos + 3];
            if ((imm8 & 0x80u) != 0u) {
                // A negative imm8 grows the frame back instead of reserving it — not a
                // prolog shape CE may undo blindly.
                return false;
            }
            delta += static_cast<int>(imm8);
            pos += 4;
            continue;
        }
        if (b == 0x48 && pos + 6 < prologLength && prologBytes[pos + 1] == 0x81 && prologBytes[pos + 2] == 0xEC) {
            unsigned int imm = 0;
            for (int i = 0; i < 4; ++i) {
                imm |= static_cast<unsigned int>(prologBytes[pos + 3 + i]) << (8 * i);
            }
            if (imm > 0x7FFFFFFFu) {
                return false;
            }
            delta += static_cast<int>(imm);
            pos += 7;
            continue;
        }

        // mov [rsp(+disp8|disp32)], r64 — REX.W (0x48..0x4F) 89 /r with rm=100 and SIB base=RSP.
        if (b >= 0x48 && b <= 0x4F && pos + 3 < prologLength && prologBytes[pos + 1] == 0x89) {
            const unsigned char modrm = prologBytes[pos + 2];
            const unsigned char mod = static_cast<unsigned char>(modrm >> 6);
            const unsigned char rm = static_cast<unsigned char>(modrm & 0x07);
            const unsigned char sib = prologBytes[pos + 3];
            const bool sibIsPlainRsp = sib == 0x24;  // scale=1, index=none, base=RSP
            if (rm == 0x04 && mod != 0x03 && sibIsPlainRsp) {
                const int instructionLength = (mod == 0x00) ? 4 : (mod == 0x01 ? 5 : 8);
                if (pos + instructionLength > prologLength) {
                    return false;
                }
                pos += instructionLength;
                continue;
            }
        }

        // A signature with fewer than four integer arguments may use the unused argument registers as scratch.
        // Replaying these writes is safe, but overwriting a live argument before entering the wrapper is not.
        if (integerArgumentCount < 4 && b >= 0x48 && b <= 0x4F && pos + 2 < prologLength && prologBytes[pos + 1] == 0x8B &&
            (prologBytes[pos + 2] & 0xC0u) == 0xC0u) {
            const unsigned destination = ((prologBytes[pos + 2] >> 3) & 7u) + ((b & 4u) ? 8u : 0u);
            const bool unusedArgument = (destination == 9 && integerArgumentCount < 4) ||
                                        (destination == 8 && integerArgumentCount < 3) ||
                                        (destination == 2 && integerArgumentCount < 2);
            if (destination == 0 || destination == 10 || destination == 11 || unusedArgument) {
                if (destination == 0)
                    raxIsEntryRsp = false;
                pos += 3;
                continue;
            }
        }

        // mov rax, [rip+disp32], e.g. the security-cookie load in AMD's ffxDestroyContext. RAX carries no
        // Windows x64 argument and the read has no side effects. Other destinations and memory forms stay refused.
        if (integerArgumentCount < 4 && b == 0x48 && pos + 6 < prologLength && prologBytes[pos + 1] == 0x8B &&
            prologBytes[pos + 2] == 0x05) {
            raxIsEntryRsp = false;
            pos += 7;
            continue;
        }

        return false;
    }

    if (out) {
        out->stackDelta = delta;
        out->restoreRbp = rbpClobbered;
        out->rbpSlotOffsetFromPrologRsp = rbpClobbered ? delta - rbpPushDelta : 0;
    }
    return true;
}

// The stack-only form: refuses any prolog whose undo would also have to restore a register.
inline bool TryComputeDeepHookPrologStackDelta(const unsigned char* prologBytes, int prologLength,
                                               int* stackDeltaOut) {
    DeepHookPrologUndo undo;
    if (!TryAnalyzeDeepHookProlog(prologBytes, prologLength, &undo) || undo.restoreRbp) {
        return false;
    }
    if (stackDeltaOut) {
        *stackDeltaOut = undo.stackDelta;
    }
    return true;
}

}  // namespace ce::inline_hook_policy
