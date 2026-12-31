#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

#include "hook/hooking/deep_hook_x86_policy.h"

namespace {
using ce::deep_hook_x86::BuildPatch;
using ce::deep_hook_x86::BuildStub;
using ce::deep_hook_x86::IsDisplacedRangeStubSafe;
using ce::deep_hook_x86::PatchSize;
using ce::deep_hook_x86::PrologUndo;
using ce::deep_hook_x86::StubSize;
using ce::deep_hook_x86::TryAnalyzeProlog;

// Prologues read from SysWOW64\dxgi.dll 10.0.26100.9711 (session 20261017_000225).
constexpr unsigned char kPresent[] = {0x8B, 0xFF, 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8,
                                      0x83, 0xEC, 0x38, 0xA1, 0xC0, 0x96, 0x0D, 0x10};
constexpr unsigned char kResizeBuffers[] = {0x8B, 0xFF, 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8,
                                            0x81, 0xEC, 0xEC, 0x00, 0x00, 0x00, 0xA1, 0xC0};
constexpr unsigned char kSetColorSpace1[] = {0x8B, 0xFF, 0x55, 0x8B, 0xEC, 0x8B, 0x4D, 0x08, 0x6A, 0x01};

uint32_t ReadRel(const unsigned char* bytes) {
    uint32_t rel = 0;
    std::memcpy(&rel, bytes, sizeof(rel));
    return rel;
}

TEST(DeepHookX86PolicyTest, HotPatchEntryResumesWithPopEbpOnly) {
    // Steam's x86 entry patch covers exactly these five bytes; resuming at +5 leaves esp == ebp.
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kPresent, 5, &undo));
    EXPECT_TRUE(undo.framePointerOnly);
    EXPECT_EQ(PatchSize(undo), 6);
}

TEST(DeepHookX86PolicyTest, ReservedSixByteSpanUndoesThroughTheFramePointer) {
    // The reserved 6-byte span ends after `and esp,-8`: only `mov esp,ebp; pop ebp` restores the entry.
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kPresent, 8, &undo));
    EXPECT_FALSE(undo.framePointerOnly);
    EXPECT_EQ(PatchSize(undo), 8);
    ASSERT_TRUE(TryAnalyzeProlog(kResizeBuffers, 14, &undo));
    EXPECT_FALSE(undo.framePointerOnly);
}

TEST(DeepHookX86PolicyTest, RefusesPrologsThatChangeRegistersOrLackAFramePointer) {
    PrologUndo undo;
    // mov ecx,[ebp+8] is not stack bookkeeping: undoing past it would hide an argument load.
    EXPECT_FALSE(TryAnalyzeProlog(kSetColorSpace1, 8, &undo));
    EXPECT_TRUE(TryAnalyzeProlog(kSetColorSpace1, 5, &undo));
    const unsigned char framePointerOmitted[] = {0x83, 0xEC, 0x10, 0x56, 0x57};
    EXPECT_FALSE(TryAnalyzeProlog(framePointerOmitted, 5, &undo));
    const unsigned char noMovEbp[] = {0x8B, 0xFF, 0x55, 0x56, 0x57};
    EXPECT_FALSE(TryAnalyzeProlog(noMovEbp, 5, &undo));
    // An instruction cut by the resume offset is never accepted.
    EXPECT_FALSE(TryAnalyzeProlog(kPresent, 7, &undo));
    EXPECT_FALSE(TryAnalyzeProlog(kPresent, 4, &undo));
}

TEST(DeepHookX86PolicyTest, AcceptsPushesAndStackReservationAfterTheFrame) {
    const unsigned char prolog[] = {0x55, 0x89, 0xE5, 0x51, 0x6A, 0xFE, 0x68, 0x11, 0x22, 0x33, 0x44,
                                    0x81, 0xEC, 0x00, 0x01, 0x00, 0x00, 0x83, 0xE4, 0xF0};
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(prolog, static_cast<int>(sizeof(prolog)), &undo));
    EXPECT_FALSE(undo.framePointerOnly);
}

TEST(DeepHookX86PolicyTest, PatchUndoesThenJumpsToTheDetourAndPadsWithNop) {
    unsigned char patch[16] = {};
    PrologUndo framePointerOnly;
    framePointerOnly.framePointerOnly = true;
    ASSERT_TRUE(BuildPatch(framePointerOnly, 0x60731175u, 0x1BB01340u, 6, patch, sizeof(patch)));
    EXPECT_EQ(patch[0], 0x5D);
    EXPECT_EQ(patch[1], 0xE9);
    EXPECT_EQ(ReadRel(patch + 2), 0x1BB01340u - (0x60731175u + 6u));

    PrologUndo fullUndo;
    std::memset(patch, 0, sizeof(patch));
    ASSERT_TRUE(BuildPatch(fullUndo, 0x60731178u, 0x1BB01340u, 11, patch, sizeof(patch)));
    EXPECT_EQ(patch[0], 0x8B);
    EXPECT_EQ(patch[1], 0xE5);
    EXPECT_EQ(patch[2], 0x5D);
    EXPECT_EQ(patch[3], 0xE9);
    EXPECT_EQ(ReadRel(patch + 4), 0x1BB01340u - (0x60731178u + 8u));
    EXPECT_EQ(patch[8], 0x90);
    EXPECT_EQ(patch[9], 0x90);
    EXPECT_EQ(patch[10], 0x90);
}

TEST(DeepHookX86PolicyTest, PatchRefusesTooFewDisplacedBytesAndWrapsRelativeJumps) {
    unsigned char patch[16] = {};
    PrologUndo fullUndo;
    EXPECT_FALSE(BuildPatch(fullUndo, 0x1000u, 0x2000u, 7, patch, sizeof(patch)));
    EXPECT_FALSE(BuildPatch(fullUndo, 0x1000u, 0x2000u, 20, patch, sizeof(patch)));
    // rel32 is modular on x86: a detour below a high patch address is reached by wrapping.
    ASSERT_TRUE(BuildPatch(fullUndo, 0xFFFFFF00u, 0x00000100u, 8, patch, sizeof(patch)));
    EXPECT_EQ(0xFFFFFF00u + 8u + ReadRel(patch + 4), 0x00000100u);
}

// Observed on this machine (CDB, review round 3): SysWOW64 dxgi.dll
// IDXGISwapChain::SetFullscreenState (vtable slot 10, dxgi+0x2FD30) opens with
//   68 C0 02 00 00    push 0x2C0
//   B8 .. .. .. ..    mov eax, imm32   (immediate not captured; representative value used)
//   E8 .. .. .. ..    call rel32       (displacement not captured; representative value used)
// The resume offset lands after `mov eax,imm32` (entry patches up to the 6-byte minimum span
// walk past the 5-byte push), so the analyzer sees exactly the ten-byte push+mov shape and the
// call rel32 lands in the displaced range, where the shared GetRipRelativeDispOffset + Rel32
// fixup relocates it.
constexpr unsigned char kSetFullscreenState[] = {0x68, 0xC0, 0x02, 0x00, 0x00, 0xB8, 0x78, 0x56, 0x34, 0x12,
                                                 0xE8, 0x40, 0x30, 0x20, 0x10};

TEST(DeepHookX86PolicyTest, AcceptsTheObservedPushImm32MovEaxShape) {
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kSetFullscreenState, 10, &undo));
    EXPECT_EQ(undo.kind, PrologUndo::Kind::kPushImm32MovEax);
    EXPECT_FALSE(undo.framePointerOnly);
    // Review round 4 layout: the inline patch is ONLY the five-byte jmp to the
    // out-of-line stub (the undo lives in the stub), so the displaced range is
    // exactly the call and the helper's return site at +15 is never covered.
    EXPECT_EQ(PatchSize(undo), 5);
    EXPECT_EQ(StubSize(undo), 8);  // add esp,4 (3) + jmp rel32 (5), out of line
}

TEST(DeepHookX86PolicyTest, RefusesTheObservedBytesOutsideTheNarrowShape) {
    PrologUndo undo;
    // The call rel32 inside the analyzed range: it would execute twice (once on the way to
    // the patch, once when the trampoline re-runs the prologue) and the verbatim prologue
    // copy would need a rel32 fixup - strict refusal keeps that invariant.
    EXPECT_FALSE(TryAnalyzeProlog(kSetFullscreenState, 15, &undo));
    // Push alone is not the accepted shape either.
    EXPECT_FALSE(TryAnalyzeProlog(kSetFullscreenState, 5, &undo));
    // Trailing byte past the two instructions.
    EXPECT_FALSE(TryAnalyzeProlog(kSetFullscreenState, 11, &undo));
    // Wrong second opcode.
    unsigned char wrongSecond[10] = {0x68, 0xC0, 0x02, 0x00, 0x00, 0xB9, 0x78, 0x56, 0x34, 0x12};
    EXPECT_FALSE(TryAnalyzeProlog(wrongSecond, 10, &undo));
    // Frame-pointer prologues still decide exactly as before (no weakening of other sites).
    EXPECT_TRUE(TryAnalyzeProlog(kPresent, 5, &undo));
    EXPECT_EQ(undo.kind, PrologUndo::Kind::kFramePointer);
    EXPECT_FALSE(TryAnalyzeProlog(kSetColorSpace1, 8, &undo));
}

TEST(DeepHookX86PolicyTest, EntryPatchIsBareJumpToStubAndNeverCoversTheReturnSite) {
    // Review round 4 invariant, byte level: for the observed prologue the resume
    // offset is +10, the call rel32 occupies [10,15) and the helper's original
    // return site is +15. The entry patch must be ONLY the five-byte jmp to the
    // out-of-line stub, so the patch range [10,15) ends exactly AT the return
    // site and never covers it.
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kSetFullscreenState, 10, &undo));
    EXPECT_EQ(PatchSize(undo), 5);
    const uint32_t resumeAddress = 0x2FD30u + 10u;   // dxgi+0x2FD30 + resume offset
    const uint32_t returnSite = resumeAddress + 5u;   // +15: the helper's return site
    const uint32_t stubAddress = 0x70000000u;         // representative stub page
    unsigned char patch[16] = {};
    ASSERT_TRUE(BuildPatch(undo, resumeAddress, stubAddress, 5, patch, sizeof(patch)));
    EXPECT_EQ(patch[0], 0xE9);
    EXPECT_EQ(ReadRel(patch + 1), stubAddress - (resumeAddress + 5u));
    // The displaced range is exactly the call: [resume, resume+5) = [10,15).
    // resume+displaceSize == returnSite, so the return site is the first byte
    // AFTER the patch range - never overwritten.
    EXPECT_EQ(resumeAddress + 5u, returnSite);
    EXPECT_TRUE(IsDisplacedRangeStubSafe(undo, kSetFullscreenState + 10, 5));
    // Suspended-thread scenario (hand-traced; no threads in a unit test): a thread
    // suspended inside the helper has IP in the helper (outside [10,15), so
    // ThreadQuiescence::IsRangeSafe passes it) and the return address +15 on its
    // stack. It resumes, the helper rets to +15, and +15 is intact original code -
    // the round-3 layout overwrote [10,18) including +15 with patch bytes, which is
    // the corruption this layout removes. The trampoline jumps back to +15 as well
    // (continueAddress = resume + displaceSize), so the detour path executes the
    // same intact instruction with the same stack shape (the re-pushed imm32 slot).
}

TEST(DeepHookX86PolicyTest, StubUndoesPushImm32ThenJumpsToDetour) {
    // The stub is reached by the entry patch's bare jmp (a jmp pushes nothing), so
    // on stub entry esp points at the pushed imm32 slot with the caller's return
    // address at +4. `add esp,4` restores the entry state, then `jmp rel32` enters
    // the detour as if called directly - the same contract the round-3 inline undo
    // provided, now out of line.
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kSetFullscreenState, 10, &undo));
    EXPECT_EQ(StubSize(undo), 8);
    unsigned char stub[16] = {};
    const uint32_t stubAddress = 0x70000000u;
    const uint32_t detourAddress = 0x1BB01340u;
    ASSERT_TRUE(BuildStub(undo, stubAddress, detourAddress, stub, sizeof(stub)));
    EXPECT_EQ(stub[0], 0x83);
    EXPECT_EQ(stub[1], 0xC4);
    EXPECT_EQ(stub[2], 0x04);
    EXPECT_EQ(stub[3], 0xE9);
    // jmp at stub+3 ends at stub+8: rel = detour - (stubAddress + 8).
    EXPECT_EQ(ReadRel(stub + 4), detourAddress - (stubAddress + 8u));
    // No stub for frame-pointer kinds (their undo stays inline, byte-for-byte).
    PrologUndo frameUndo;
    EXPECT_EQ(StubSize(frameUndo), 0);
    EXPECT_FALSE(BuildStub(frameUndo, stubAddress, detourAddress, stub, sizeof(stub)));
}

TEST(DeepHookX86PolicyTest, StubGateRefusesNonCallDisplacedRanges) {
    PrologUndo undo;
    ASSERT_TRUE(TryAnalyzeProlog(kSetFullscreenState, 10, &undo));
    // Exactly the five-byte near call at the resume offset: accepted.
    EXPECT_TRUE(IsDisplacedRangeStubSafe(undo, kSetFullscreenState + 10, 5));
    // A wider displaced range would cover the return site: refused.
    EXPECT_FALSE(IsDisplacedRangeStubSafe(undo, kSetFullscreenState + 10, 8));
    // Not a near call at the resume offset (e.g. an indirect call, whose return
    // site would fall inside a wider patch): refused.
    const unsigned char indirectCall[] = {0xFF, 0xD0, 0x90, 0x90, 0x90};
    EXPECT_FALSE(IsDisplacedRangeStubSafe(undo, indirectCall, 5));
    // Frame-pointer kinds are never gated (no stub, inline undo unchanged).
    PrologUndo frameUndo;
    EXPECT_TRUE(IsDisplacedRangeStubSafe(frameUndo, indirectCall, 8));
    EXPECT_TRUE(IsDisplacedRangeStubSafe(frameUndo, nullptr, 0));
}

TEST(DeepHookX86PolicyTest, Rel32FixupLandsTheDisplacedCallOnItsAbsoluteTarget) {
    // Requirement (b) math for the call rel32 in the displaced range: the shared relocation
    // computes absoluteTarget = original instruction end + original disp, then
    // newRel = Rel32(trampoline instruction end, absoluteTarget). Pin that round-trip.
    const uint32_t originalCallAddress = 0x2FD30u + 10u;  // dxgi+0x2FD30 + resume offset 10
    const uint32_t originalDisp = ReadRel(kSetFullscreenState + 11);  // disp field of the E8 at +10
    const uint32_t absoluteTarget = originalCallAddress + 5u + originalDisp;
    const uint32_t trampolineCallAddress = 0x70000000u;  // representative trampoline page
    const uint32_t newRel = ce::deep_hook_x86::Rel32(trampolineCallAddress + 5u, absoluteTarget);
    EXPECT_EQ(trampolineCallAddress + 5u + newRel, absoluteTarget)
        << "the relocated call must land on the same absolute target (rel32 wraps mod 2^32)";
}

}  // namespace
