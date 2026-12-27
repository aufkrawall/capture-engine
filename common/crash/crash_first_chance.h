#pragma once

// First-chance fault bookkeeping for the vectored crash handler.
//
// A first-chance hardware fault is not a crash: managed and JIT runtimes,
// emulators and anti-tamper code raise and handle them as control flow (see
// ce::crash_dump_policy::ClassifyFirstChanceException). The handler therefore
// records foreign faults' records and contexts here - into fixed static slots,
// with no allocation, lock or I/O - and the dump is taken when the process
// actually dies of it. That happens either through the unhandled filter or
// through a termination that follows the fault
// (ce::crash_dump_policy::IsTerminationFollowingUnresolvedFault). The latter
// is where the recorded context is used, so the dump still names the faulting
// instruction. Hardware faults in the module hosting CE's handler instead
// dump immediately: application SEH can consume them without a crash exit.

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace ce::crash_first_chance {

// Records `pointers` as the calling thread's most recent unresolved fault, with
// the time and (x64) the first few KiB of its stack.
// Never allocates, locks or blocks; if every slot is busy the record is dropped
// and counted.
void RecordFault(const EXCEPTION_POINTERS* pointers);

// Forgets the calling thread's recorded fault (a handler resumed execution).
void ClearFaultForCurrentThread();

// Copies the calling thread's recorded fault. False when there is none.
bool CopyFaultForCurrentThread(EXCEPTION_RECORD* record, CONTEXT* context);

// One line about the calling thread's recorded fault: code, address, when it was
// raised ("t=" is GetTickCount64, the FG transition trace's clock; "ageMs" is
// how long ago) and the call chain at that moment. A crash reporter can hold a
// dying process for seconds between the two, and its exit path overwrites the
// faulting stack, so neither can be read from the dump. False when there is no
// recorded fault. For the termination path: it walks the stack and allocates.
bool DescribeFaultForCurrentThread(char* out, size_t outSize);

// True when the calling thread is executing inside exception dispatch right
// now: an exception filter, a vectored handler or an unwinding frame between
// the raise and its resolution. Resolved from the return addresses on the
// thread's own stack (KiUserExceptionDispatcher / RtlRaiseException frames).
bool IsCurrentThreadInsideExceptionDispatch();

// True when Windows' own UnhandledExceptionFilter runs on the calling thread: no
// handler took the exception, and the process is dying of it.
bool IsCurrentThreadInsideUnhandledExceptionFilter();

// Registers the vectored continue handler that clears a thread's record when
// any handler resolves the exception by continuing execution, and caches the
// dispatcher address ranges. Called once from InstallCrashHandler.
void Install();

// Tests the immutable image range cached at installation, with no loader walk
// or locks on the exception path. Only faults in CE's own code qualify.
bool IsAddressInHandlerModule(const void* address);

struct Statistics {
    uint64_t recorded = 0;
    uint64_t resolvedByContinue = 0;
    uint64_t dropped = 0;
};
Statistics GetStatistics();

struct FaultCandidate {
    DWORD threadId = 0;
    DWORD exceptionCode = 0;
    uintptr_t instructionAddress = 0;
    uint64_t sequence = 0;
    bool onTerminatingThread = false;
};

void SetDiagnosticArmEnabled(bool enabled);
bool IsDiagnosticArmEnabled();
inline constexpr size_t kFaultCandidateHistoryCapacity = 16;
size_t CopyFaultCandidates(FaultCandidate* outCandidates, size_t maxCandidates);
bool FindBestFaultCandidate(FaultCandidate* outCandidate, DWORD terminatingThreadId, DWORD exitCode);

#ifdef CE_UNIT_TESTS
void ResetForTesting();
bool IsAddressInDispatcherForTesting(const void* address);
void SetBeforeClearForTesting(void (*hook)());
bool TakeOverCurrentFaultForTesting(DWORD newOwner);
bool HasFaultOwnerForTesting(DWORD owner);
#endif

}  // namespace ce::crash_first_chance
