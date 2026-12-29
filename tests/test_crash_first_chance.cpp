#include <gtest/gtest.h>

#include <windows.h>

#include <atomic>
#include <cstring>
#include <string>
#include <thread>

#include "common/crash/crash_first_chance.h"

namespace {

constexpr DWORD kTestFaultCode = 0xC0DE0001UL;  // error severity, no customer bit
constexpr DWORD kTestRaiseCode = 0xE0DE0002UL;

std::atomic<bool> g_SawDispatchInsideHandler{false};
std::atomic<int> g_HandlerMode{0};  // 0 = inert, 1 = observe dispatch, 2 = record and resume

LONG CALLBACK TestVectoredHandler(PEXCEPTION_POINTERS pointers) {
    if (!pointers || !pointers->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = pointers->ExceptionRecord->ExceptionCode;
    if (code != kTestFaultCode && code != kTestRaiseCode)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_HandlerMode.load() == 1)
        g_SawDispatchInsideHandler.store(ce::crash_first_chance::IsCurrentThreadInsideExceptionDispatch());
    if (g_HandlerMode.load() == 2)
        ce::crash_first_chance::RecordFault(pointers);
    // RaiseException is continuable: resuming returns from RaiseException.
    return EXCEPTION_CONTINUE_EXECUTION;
}

EXCEPTION_POINTERS MakeFault(EXCEPTION_RECORD& record, CONTEXT& context) {
    record = {};
    record.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    record.ExceptionAddress = reinterpret_cast<void*>(0x1234);
    RtlCaptureContext(&context);
    EXCEPTION_POINTERS pointers = {};
    pointers.ExceptionRecord = &record;
    pointers.ContextRecord = &context;
    return pointers;
}

#ifdef _WIN64
std::string OffsetInImage(const void* address) {
    PVOID base = nullptr;
    RtlPcToFileHeader(const_cast<void*>(address), &base);
    char text[32];
    snprintf(text, sizeof(text), "+0x%llX",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(base)));
    return text;
}

// Runs `body` below a frame larger than the saved window, whose content is zero: a walk that trusted it would
// take the zeros for the thread's end.
template <typename Body>
__attribute__((noinline)) void BelowALargeFrame(Body&& body) {
    volatile unsigned char frame[32768];
    for (volatile unsigned char& byte : frame)
        byte = 0;
    body();
    frame[0] = 1;
}

struct FaultCallers {
    const void* inner = nullptr;
    const void* outer = nullptr;
};

__attribute__((noinline)) int FaultInner(FaultCallers* callers, bool nullCall) {
    callers->inner = __builtin_return_address(0);
    EXCEPTION_RECORD record;
    CONTEXT context;
    const EXCEPTION_POINTERS pointers = MakeFault(record, context);
    // Again from here: MakeFault's frame is gone once it returned, and the next call writes over what its unwinding needs.
    RtlCaptureContext(&context);
    if (nullCall) {
        // `call` through a null pointer: RIP is 0 and only the return address was pushed.
        DWORD64 imageBase = 0;
        const PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(context.Rip, &imageBase, nullptr);
        PVOID handlerData = nullptr;
        DWORD64 establisherFrame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, context.Rip, entry, &context, &handlerData, &establisherFrame,
                         nullptr);
        context.Rip = 0;
        context.Rsp -= sizeof(DWORD64);
    }
    ce::crash_first_chance::RecordFault(&pointers);
    volatile int keep = 1;
    return keep;
}

__attribute__((noinline)) int FaultOuter(FaultCallers* callers, bool nullCall) {
    callers->outer = __builtin_return_address(0);
    volatile int keep = FaultInner(callers, nullCall);
    return keep + 1;  // not a tail call
}

// What CE's exit path does to the faulting frames: it runs where they were.
__attribute__((noinline)) void ReuseTheStack() {
    volatile unsigned char frames[16384];
    for (volatile unsigned char& byte : frames)
        byte = 0;
}
#endif

}  // namespace

TEST(CrashFirstChanceTest, RecordedFaultIsThreadLocalAndClearable) {
    ce::crash_first_chance::ResetForTesting();
    EXCEPTION_RECORD record;
    CONTEXT context;
    EXCEPTION_POINTERS pointers = MakeFault(record, context);
    ce::crash_first_chance::RecordFault(&pointers);

    EXCEPTION_RECORD copied = {};
    CONTEXT copiedContext = {};
    ASSERT_TRUE(ce::crash_first_chance::CopyFaultForCurrentThread(&copied, &copiedContext));
    EXPECT_EQ(copied.ExceptionCode, static_cast<DWORD>(EXCEPTION_ACCESS_VIOLATION));
    EXPECT_EQ(copied.ExceptionAddress, reinterpret_cast<void*>(0x1234));
    EXPECT_EQ(copied.ExceptionRecord, nullptr) << "the nested chain points into the faulting stack";

    bool otherThreadSeesIt = true;
    std::thread other(
        [&]() { otherThreadSeesIt = ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr); });
    other.join();
    EXPECT_FALSE(otherThreadSeesIt);

    ce::crash_first_chance::ClearFaultForCurrentThread();
    EXPECT_FALSE(ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr));
}

// Session dargo5: the game died 6 s after the fault, and CE's exit path had run over the faulting stack, so the dump
// showed zeros where the callers were. The description has to come from what was saved when the fault was raised.
TEST(CrashFirstChanceTest, DescriptionNamesTheCallersAfterTheirStackWasReused) {
    ce::crash_first_chance::ResetForTesting();
    char text[1600];
    EXPECT_FALSE(ce::crash_first_chance::DescribeFaultForCurrentThread(text, sizeof(text)));
#ifdef _WIN64
    for (const bool nullCall : {false, true}) {
        FaultCallers callers;
        const uint64_t before = GetTickCount64();
        BelowALargeFrame([&] { FaultOuter(&callers, nullCall); });
        const uint64_t after = GetTickCount64();
        ReuseTheStack();
        ASSERT_TRUE(ce::crash_first_chance::DescribeFaultForCurrentThread(text, sizeof(text)));
        const std::string described = text;
        EXPECT_NE(described.find("code=0xC0000005"), std::string::npos) << described;
        EXPECT_NE(described.find(" ageMs="), std::string::npos) << described;
        const size_t clock = described.find(" t=");
        ASSERT_NE(clock, std::string::npos) << described;
        const uint64_t recordedAt = std::stoull(described.substr(clock + 3));
        EXPECT_GE(recordedAt, before);
        EXPECT_LE(recordedAt, after);

        const size_t inner = described.find(OffsetInImage(callers.inner));
        const size_t outer = described.find(OffsetInImage(callers.outer));
        ASSERT_NE(inner, std::string::npos) << described;
        ASSERT_NE(outer, std::string::npos) << described;
        EXPECT_LT(inner, outer) << "innermost caller first: " << described;
        EXPECT_EQ(described.find("ce=0"), std::string::npos) << "this image is the one running CE's code here";

        // The chain leaves the saved window inside BelowALargeFrame, so it must not claim to have reached the end.
        EXPECT_NE(described.find("complete=0"), std::string::npos) << described;
        RecordProperty(nullCall ? "nullCall" : "fault", described);

        char tiny[40];
        std::memset(tiny, 'x', sizeof(tiny));
        ASSERT_TRUE(ce::crash_first_chance::DescribeFaultForCurrentThread(tiny, sizeof(tiny)));
        EXPECT_LT(std::strlen(tiny), sizeof(tiny));
        // Describing leaves the record usable for the dump that follows.
        EXPECT_TRUE(ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr));
    }
#endif
    ce::crash_first_chance::ResetForTesting();
}

// A thread id reused after its thread exited must not inherit that thread's
// fault: the recorded stack pointer is outside the new thread's stack.
TEST(CrashFirstChanceTest, RecordFromAnotherStackIsNotThisThreadsFault) {
    ce::crash_first_chance::ResetForTesting();
    EXCEPTION_RECORD record;
    CONTEXT context;
    EXCEPTION_POINTERS pointers = MakeFault(record, context);
#ifdef _WIN64
    context.Rsp = 0x10;
#else
    context.Esp = 0x10;
#endif
    ce::crash_first_chance::RecordFault(&pointers);
    EXPECT_FALSE(ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr));
    char text[256];
    EXPECT_FALSE(ce::crash_first_chance::DescribeFaultForCurrentThread(text, sizeof(text)));
    ce::crash_first_chance::ResetForTesting();
}

TEST(CrashFirstChanceTest, HandlerModuleIdentityIsExactAndRejectsForeignAddresses) {
    ce::crash_first_chance::Install();
    EXPECT_TRUE(ce::crash_first_chance::IsAddressInHandlerModule(
        reinterpret_cast<const void*>(&ce::crash_first_chance::Install)));
    EXPECT_FALSE(ce::crash_first_chance::IsAddressInHandlerModule(nullptr));
    EXPECT_FALSE(ce::crash_first_chance::IsAddressInHandlerModule(reinterpret_cast<const void*>(-1)));
    EXPECT_FALSE(ce::crash_first_chance::IsAddressInHandlerModule(
        reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlRaiseException"))));
}

TEST(CrashFirstChanceTest, DispatchIsDetectedOnlyWhileAnExceptionIsBeingDispatched) {
    EXPECT_FALSE(ce::crash_first_chance::IsCurrentThreadInsideExceptionDispatch());

    PVOID handler = AddVectoredExceptionHandler(1, TestVectoredHandler);
    ASSERT_NE(handler, nullptr);
    g_HandlerMode.store(1);
    g_SawDispatchInsideHandler.store(false);
    RaiseException(kTestRaiseCode, 0, 0, nullptr);
    g_HandlerMode.store(0);
    RemoveVectoredExceptionHandler(handler);

    EXPECT_TRUE(g_SawDispatchInsideHandler.load()) << "a vectored handler runs inside RtlRaiseException";
    EXPECT_FALSE(ce::crash_first_chance::IsCurrentThreadInsideExceptionDispatch());
}

// Windows calls a title's top-level filter - a crash reporter - from inside UnhandledExceptionFilter.
TEST(CrashFirstChanceTest, TheUnhandledFilterIsDetectedOnlyWhileItRuns) {
    if (IsDebuggerPresent())
        GTEST_SKIP() << "UnhandledExceptionFilter hands the exception to the debugger";
    static bool s_sawUnhandledFilter;
    s_sawUnhandledFilter = false;
    EXPECT_FALSE(ce::crash_first_chance::IsCurrentThreadInsideUnhandledExceptionFilter());

    EXCEPTION_RECORD record;
    CONTEXT context;
    EXCEPTION_POINTERS pointers = MakeFault(record, context);
    // AddressSanitizer's top-level filter reports an access violation as its own finding and ends the process; it
    // passes a code it does not know on to the filter set below.
    record.ExceptionCode = kTestFaultCode;
    const auto previous = SetUnhandledExceptionFilter([](EXCEPTION_POINTERS*) -> LONG {
        s_sawUnhandledFilter = ce::crash_first_chance::IsCurrentThreadInsideUnhandledExceptionFilter();
        return EXCEPTION_EXECUTE_HANDLER;
    });
    UnhandledExceptionFilter(&pointers);
    SetUnhandledExceptionFilter(previous);

    EXPECT_TRUE(s_sawUnhandledFilter);
    EXPECT_FALSE(ce::crash_first_chance::IsCurrentThreadInsideUnhandledExceptionFilter());
}

// Mono's and the JVM's vectored handlers resolve their faults by resuming
// execution; the continue handler must then forget the recorded fault so a
// later non-zero exit is not blamed on it.
TEST(CrashFirstChanceTest, ResumingExecutionClearsTheRecordedFault) {
    ce::crash_first_chance::ResetForTesting();
    ce::crash_first_chance::Install();
    PVOID handler = AddVectoredExceptionHandler(1, TestVectoredHandler);
    ASSERT_NE(handler, nullptr);
    g_HandlerMode.store(2);
    const auto before = ce::crash_first_chance::GetStatistics();
    RaiseException(kTestFaultCode, 0, 0, nullptr);
    g_HandlerMode.store(0);
    RemoveVectoredExceptionHandler(handler);

    const auto after = ce::crash_first_chance::GetStatistics();
    EXPECT_EQ(after.recorded, before.recorded + 1);
    EXPECT_EQ(after.resolvedByContinue, before.resolvedByContinue + 1);
    EXPECT_FALSE(ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr));
}

TEST(CrashFirstChanceTest, ClearCannotEraseAnOwnerThatTookOverAfterTheLookup) {
    ce::crash_first_chance::ResetForTesting();
    EXCEPTION_RECORD record;
    CONTEXT context;
    const auto fault = MakeFault(record, context);
    ce::crash_first_chance::RecordFault(&fault);
    ce::crash_first_chance::SetBeforeClearForTesting([] {
        ASSERT_TRUE(ce::crash_first_chance::TakeOverCurrentFaultForTesting(0x7654));
    });
    ce::crash_first_chance::ClearFaultForCurrentThread();
    ce::crash_first_chance::SetBeforeClearForTesting(nullptr);
    EXPECT_TRUE(ce::crash_first_chance::HasFaultOwnerForTesting(0x7654));
    EXPECT_FALSE(ce::crash_first_chance::CopyFaultForCurrentThread(nullptr, nullptr));
    ce::crash_first_chance::ResetForTesting();
}
