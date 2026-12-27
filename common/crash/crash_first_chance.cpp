#include "crash_first_chance.h"

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>

#include "common/platform/bounded_diagnostic_history.h"
#include "crash_stack_overflow_walk.h"

namespace ce::crash_first_chance {

namespace {

// One slot per thread that recorded a fault. A thread reuses its own slot; a
// new thread claims a free one, and when none is free it takes over the slot
// its id hashes to. A slot is only ever written by the thread that owns it, and
// only read back by that same thread at termination, so the per-slot `writing`
// flag exists solely to keep a takeover from tearing a concurrent record.
// Enough for a few dozen frames above the fault; a fixed copy per fault keeps
// the exception path free of unwinding.
#ifdef _WIN64
constexpr size_t kStackWindowBytes = 8192;
#else
constexpr size_t kStackWindowBytes = 8;  // nothing walks it on x86
#endif

struct alignas(16) FaultSlot {
    std::atomic<DWORD> threadId{0};
    std::atomic<bool> writing{false};
    std::atomic<uint64_t> sequence{0};
    EXCEPTION_RECORD record{};
    CONTEXT context{};
    ULONGLONG recordedAtMs = 0;
    size_t stackBytes = 0;
    uint8_t stack[kStackWindowBytes];
};

constexpr size_t kSlotCount = 64;
FaultSlot g_Slots[kSlotCount];

struct CandidateRecord {
    FaultCandidate fault;
    uint64_t armEpoch = 0;
};

BoundedDiagnosticHistory<CandidateRecord, kFaultCandidateHistoryCapacity> g_CandidateHistory;
// Low bit is the arm state. A new arm gets a fresh epoch so histories cannot cross sessions.
std::atomic<uint64_t> g_DiagnosticArmEpoch{0};

std::atomic<uint64_t> g_Recorded{0};
std::atomic<uint64_t> g_ResolvedByContinue{0};
std::atomic<uint64_t> g_Dropped{0};

struct AddressRange {
    uintptr_t begin = 0;
    uintptr_t end = 0;
};
AddressRange g_DispatcherRanges[2];
AddressRange g_UnhandledFilterRange;
std::atomic<bool> g_DispatcherRangesResolved{false};
std::atomic<bool> g_Installed{false};
std::atomic<uintptr_t> g_HandlerModuleBegin{0};
std::atomic<size_t> g_HandlerModuleSize{0};

void ResolveHandlerModuleRange() {
    if (g_HandlerModuleSize.load(std::memory_order_acquire) != 0)
        return;
    MEMORY_BASIC_INFORMATION memory{};
    if (!VirtualQuery(reinterpret_cast<const void*>(&Install), &memory, sizeof(memory)) || !memory.AllocationBase)
        return;
    const auto* dos = static_cast<const IMAGE_DOS_HEADER*>(memory.AllocationBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const uint8_t*>(dos) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;
    g_HandlerModuleBegin.store(reinterpret_cast<uintptr_t>(dos), std::memory_order_relaxed);
    g_HandlerModuleSize.store(nt->OptionalHeader.SizeOfImage, std::memory_order_release);
}

AddressRange ResolveFunctionRange(HMODULE module, const char* exportName, uintptr_t x86Size = 0x100) {
    AddressRange range;
    const auto address = reinterpret_cast<uintptr_t>(GetProcAddress(module, exportName));
    if (!address)
        return range;
#ifdef _WIN64
    DWORD64 imageBase = 0;
    if (const PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(address, &imageBase, nullptr)) {
        range.begin = static_cast<uintptr_t>(imageBase + function->BeginAddress);
        range.end = static_cast<uintptr_t>(imageBase + function->EndAddress);
        return range;
    }
#endif
    // No unwind table to ask (x86): the functions are shorter than this, and
    // only a return address inside them can match.
    range.begin = address;
    range.end = address + x86Size;
    return range;
}

void ResolveDispatcherRanges() {
    if (g_DispatcherRangesResolved.load(std::memory_order_acquire))
        return;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll)
        return;
    // Hardware faults are dispatched from KiUserExceptionDispatcher; software
    // raises (RaiseException, C++ throw) dispatch from inside RtlRaiseException.
    g_DispatcherRanges[0] = ResolveFunctionRange(ntdll, "KiUserExceptionDispatcher");
    g_DispatcherRanges[1] = ResolveFunctionRange(ntdll, "RtlRaiseException");
    if (HMODULE kernelBase = GetModuleHandleW(L"kernelbase.dll"))
        g_UnhandledFilterRange = ResolveFunctionRange(kernelBase, "UnhandledExceptionFilter", 0x400);
    g_DispatcherRangesResolved.store(true, std::memory_order_release);
}

bool IsInRange(const AddressRange& range, uintptr_t address) {
    return range.begin != 0 && address >= range.begin && address < range.end;
}

bool IsInDispatcher(uintptr_t address) {
    return IsInRange(g_DispatcherRanges[0], address) || IsInRange(g_DispatcherRanges[1], address);
}

bool IsInUnhandledFilter(uintptr_t address) {
    return IsInRange(g_UnhandledFilterRange, address);
}

bool HasCallerFrame(bool (*matches)(uintptr_t)) {
    ResolveDispatcherRanges();
    void* frames[62] = {};
    const USHORT frameCount = RtlCaptureStackBackTrace(0, static_cast<DWORD>(std::size(frames)), frames, nullptr);
    return std::any_of(frames, frames + frameCount,
                       [matches](void* frame) { return matches(reinterpret_cast<uintptr_t>(frame)); });
}

FaultSlot* FindOwnSlot(DWORD threadId) {
    for (FaultSlot& slot : g_Slots) {
        if (slot.threadId.load(std::memory_order_acquire) == threadId)
            return &slot;
    }
    return nullptr;
}

bool TryClaimSlotForWrite(FaultSlot& slot, DWORD expectedThreadId, DWORD newThreadId) {
    bool expectedWriting = false;
    if (!slot.writing.compare_exchange_strong(expectedWriting, true, std::memory_order_acq_rel))
        return false;
    const DWORD currentOwner = slot.threadId.load(std::memory_order_acquire);
    if (currentOwner != expectedThreadId && currentOwner != newThreadId) {
        slot.writing.store(false, std::memory_order_release);
        return false;
    }
    slot.sequence.fetch_add(1, std::memory_order_acq_rel);
    slot.threadId.store(newThreadId, std::memory_order_release);
    return true;
}

bool TryTakeOverSlotForWrite(FaultSlot& slot, DWORD newThreadId) {
    bool expectedWriting = false;
    if (!slot.writing.compare_exchange_strong(expectedWriting, true, std::memory_order_acq_rel))
        return false;
    slot.sequence.fetch_add(1, std::memory_order_acq_rel);
    slot.threadId.store(newThreadId, std::memory_order_release);
    return true;
}

// Internal test interleave seam; these helpers are not part of the exported crash API.
std::atomic<void (*)()> g_BeforeClearForTesting{nullptr};

bool ClearOwnedFault(DWORD threadId) {
    FaultSlot* slot = FindOwnSlot(threadId);
    if (!slot) return false;
    if (const auto hook = g_BeforeClearForTesting.load(std::memory_order_acquire)) hook();
    if (!TryClaimSlotForWrite(*slot, threadId, threadId)) return false;
    slot->threadId.store(0, std::memory_order_release);
    slot->sequence.fetch_add(1, std::memory_order_release);
    slot->writing.store(false, std::memory_order_release);
    return true;
}

uintptr_t StackPointerOf(const CONTEXT& context) {
#ifdef _WIN64
    return static_cast<uintptr_t>(context.Rsp);
#else
    return static_cast<uintptr_t>(context.Esp);
#endif
}

// The handler runs below the faulting RSP on the same stack, so everything from
// there up to the stack's base is committed.
size_t CopyStackWindow(const CONTEXT& context, uint8_t* window) {
#ifdef _WIN64
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const uintptr_t source = StackPointerOf(context);
    const auto low = reinterpret_cast<uintptr_t>(tib->StackLimit);
    const auto high = reinterpret_cast<uintptr_t>(tib->StackBase);
    if (source < low || source >= high)
        return 0;
    const size_t bytes = std::min(kStackWindowBytes, static_cast<size_t>(high - source));
    // Not memcpy: AddressSanitizer's interceptor rejects reads of other frames.
    __movsb(window, reinterpret_cast<const uint8_t*>(source), bytes);
    return bytes;
#else
    (void)context;
    (void)window;
    return 0;
#endif
}

// Thread ids are reused. A record left behind by an exited thread whose id
// this thread now carries faulted on a different stack.
bool FaultedOnCurrentThreadStack(const CONTEXT& context) {
    ULONG_PTR stackLow = 0;
    ULONG_PTR stackHigh = 0;
    GetCurrentThreadStackLimits(&stackLow, &stackHigh);
    const uintptr_t faultStack = StackPointerOf(context);
    return faultStack >= stackLow && faultStack < stackHigh;
}

LONG CALLBACK FirstChanceContinueHandler(PEXCEPTION_POINTERS) {
    // Continue handlers run when a handler resumed execution
    // (EXCEPTION_CONTINUE_EXECUTION): the fault this thread recorded is
    // resolved - Mono's and the JVM's vectored handlers take exactly this path.
    if (ClearOwnedFault(GetCurrentThreadId()))
        g_ResolvedByContinue.fetch_add(1, std::memory_order_relaxed);
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void RecordFault(const EXCEPTION_POINTERS* pointers) {
    if (!pointers || !pointers->ExceptionRecord || !pointers->ContextRecord)
        return;
    const DWORD threadId = GetCurrentThreadId();
    FaultSlot* slot = FindOwnSlot(threadId);
    if (slot && !TryClaimSlotForWrite(*slot, threadId, threadId)) {
        slot = nullptr;
    }
    if (!slot) {
        for (FaultSlot& candidate : g_Slots) {
            if (candidate.threadId.load(std::memory_order_relaxed) == 0 &&
                TryClaimSlotForWrite(candidate, 0, threadId)) {
                slot = &candidate;
                break;
            }
        }
    }
    if (!slot) {
        FaultSlot& fallback = g_Slots[(threadId / 4) % kSlotCount];
        if (!TryTakeOverSlotForWrite(fallback, threadId)) {
            g_Dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        slot = &fallback;
    }
    slot->record = *pointers->ExceptionRecord;
    // Never follow the nested chain into the faulting stack.
    slot->record.ExceptionRecord = nullptr;
    slot->context = *pointers->ContextRecord;
    // The copy holds only the fixed CONTEXT; an XSTATE flag would make dbghelp
    // read the extended area that follows the original on the faulting stack.
    slot->context.ContextFlags &= ~static_cast<DWORD>(0x40);
    slot->recordedAtMs = GetTickCount64();
    slot->stackBytes = CopyStackWindow(slot->context, slot->stack);
    slot->sequence.fetch_add(1, std::memory_order_release);
    slot->writing.store(false, std::memory_order_release);
    g_Recorded.fetch_add(1, std::memory_order_relaxed);

    const uint64_t armEpoch = g_DiagnosticArmEpoch.load(std::memory_order_acquire);
    if (armEpoch & 1) {
        g_CandidateHistory.Append({
            {threadId, pointers->ExceptionRecord->ExceptionCode,
             reinterpret_cast<uintptr_t>(pointers->ExceptionRecord->ExceptionAddress)},
            armEpoch,
        });
    }
}

void ClearFaultForCurrentThread() {
    ClearOwnedFault(GetCurrentThreadId());
}

bool CopyFaultForCurrentThread(EXCEPTION_RECORD* record, CONTEXT* context) {
    const DWORD threadId = GetCurrentThreadId();
    FaultSlot* slot = FindOwnSlot(threadId);
    if (!slot)
        return false;
    // Claim the slot while copying non-atomic CONTEXT/EXCEPTION_RECORD payloads.
    // A seqlock retry alone would still permit a C++ data race with takeover.
    if (!TryClaimSlotForWrite(*slot, threadId, threadId)) return false;
    EXCEPTION_RECORD recordCopy = slot->record;
    CONTEXT contextCopy = slot->context;
    slot->sequence.fetch_add(1, std::memory_order_release);
    slot->writing.store(false, std::memory_order_release);
    if (!FaultedOnCurrentThreadStack(contextCopy))
        return false;
    if (record)
        *record = recordCopy;
    if (context)
        *context = contextCopy;
    return true;
}

bool DescribeFaultForCurrentThread(char* out, size_t outSize) {
    if (!out || outSize == 0)
        return false;
    out[0] = '\0';
    const DWORD threadId = GetCurrentThreadId();
    FaultSlot* slot = FindOwnSlot(threadId);
    // The claim is held over the walk, which reads the slot's window in place.
    if (!slot || !TryClaimSlotForWrite(*slot, threadId, threadId))
        return false;
    const bool ownFault = FaultedOnCurrentThreadStack(slot->context);
    if (ownFault) {
        const int prefix = std::snprintf(
            out, outSize, "code=0x%08lX addr=%p tid=%lu t=%llu ageMs=%llu ", slot->record.ExceptionCode,
            slot->record.ExceptionAddress, threadId, static_cast<unsigned long long>(slot->recordedAtMs),
            static_cast<unsigned long long>(GetTickCount64() - slot->recordedAtMs));
        const size_t used = prefix > 0 ? std::min(static_cast<size_t>(prefix), outSize - 1) : 0;
        if (!ce::crash_stack::FormatRecordedStack(slot->context, slot->stack, slot->stackBytes, out + used,
                                                  outSize - used))
            std::snprintf(out + used, outSize - used, "stack: not recorded");
    }
    slot->sequence.fetch_add(1, std::memory_order_release);
    slot->writing.store(false, std::memory_order_release);
    return ownFault;
}

bool IsCurrentThreadInsideExceptionDispatch() {
    return HasCallerFrame(IsInDispatcher);
}

bool IsCurrentThreadInsideUnhandledExceptionFilter() {
    return HasCallerFrame(IsInUnhandledFilter);
}

void Install() {
    ResolveHandlerModuleRange();
    ResolveDispatcherRanges();
    bool expected = false;
    if (!g_Installed.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    AddVectoredContinueHandler(1, FirstChanceContinueHandler);
}

bool IsAddressInHandlerModule(const void* address) {
    const size_t size = g_HandlerModuleSize.load(std::memory_order_acquire);
    const uintptr_t begin = g_HandlerModuleBegin.load(std::memory_order_relaxed);
    const uintptr_t value = reinterpret_cast<uintptr_t>(address);
    return size != 0 && value >= begin && value - begin < size;
}

Statistics GetStatistics() {
    Statistics statistics;
    statistics.recorded = g_Recorded.load(std::memory_order_relaxed);
    statistics.resolvedByContinue = g_ResolvedByContinue.load(std::memory_order_relaxed);
    statistics.dropped = g_Dropped.load(std::memory_order_relaxed);
    return statistics;
}

void SetDiagnosticArmEnabled(bool enabled) {
    uint64_t epoch = g_DiagnosticArmEpoch.load(std::memory_order_relaxed);
    while (!g_DiagnosticArmEpoch.compare_exchange_weak(
        epoch, ((epoch & ~uint64_t{1}) + 2) | static_cast<uint64_t>(enabled), std::memory_order_release,
        std::memory_order_relaxed)) {
    }
}

bool IsDiagnosticArmEnabled() {
    return (g_DiagnosticArmEpoch.load(std::memory_order_acquire) & 1) != 0;
}

size_t CopyFaultCandidates(FaultCandidate* outCandidates, size_t maxCandidates) {
    if (!outCandidates || maxCandidates == 0) {
        return 0;
    }
    const uint64_t armEpoch = g_DiagnosticArmEpoch.load(std::memory_order_acquire);
    size_t count = 0;
    g_CandidateHistory.VisitRecent([&](uint64_t sequence, const CandidateRecord& candidate) {
        if (candidate.armEpoch == armEpoch && count < maxCandidates) {
            outCandidates[count] = candidate.fault;
            outCandidates[count++].sequence = sequence;
        }
    });
    return count;
}

bool FindBestFaultCandidate(FaultCandidate* outCandidate, DWORD terminatingThreadId, DWORD exitCode) {
    if (!outCandidate) {
        return false;
    }
    const uint64_t armEpoch = g_DiagnosticArmEpoch.load(std::memory_order_acquire);
    int bestRank = 0;
    g_CandidateHistory.VisitRecent([&](uint64_t sequence, const CandidateRecord& candidate) {
        if (candidate.armEpoch != armEpoch) {
            return;
        }
        const bool sameThread = candidate.fault.threadId == terminatingThreadId;
        const bool matchingCode = exitCode != 0 && candidate.fault.exceptionCode == exitCode;
        const int rank = sameThread ? 3 : matchingCode ? 2 : 1;
        if (rank >= bestRank) {
            bestRank = rank;
            *outCandidate = candidate.fault;
            outCandidate->sequence = sequence;
            outCandidate->onTerminatingThread = sameThread;
        }
    });
    return bestRank != 0;
}

void SetBeforeClearForTesting(void (*hook)()) { g_BeforeClearForTesting.store(hook, std::memory_order_release); }
bool TakeOverCurrentFaultForTesting(DWORD newOwner) {
    auto* slot = FindOwnSlot(GetCurrentThreadId());
    if (!slot || !TryTakeOverSlotForWrite(*slot, newOwner)) return false;
    slot->sequence.fetch_add(1, std::memory_order_release);
    slot->writing.store(false, std::memory_order_release);
    return true;
}
bool HasFaultOwnerForTesting(DWORD owner) { return FindOwnSlot(owner) != nullptr; }

void ResetForTesting() {
    g_BeforeClearForTesting.store(nullptr, std::memory_order_release);
    g_DiagnosticArmEpoch.store(0, std::memory_order_relaxed);
    g_CandidateHistory.ResetForTesting();
    for (FaultSlot& slot : g_Slots) {
        slot.threadId.store(0, std::memory_order_release);
        slot.sequence.store(0, std::memory_order_release);
        slot.writing.store(false, std::memory_order_release);
    }
}

bool IsAddressInDispatcherForTesting(const void* address) {
    ResolveDispatcherRanges();
    return IsInDispatcher(reinterpret_cast<uintptr_t>(address));
}

}  // namespace ce::crash_first_chance
