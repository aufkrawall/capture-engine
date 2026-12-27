// A DLL that is unloaded and loaded again at its old address has fresh bytes and none of CE's hooks. Hooking all of its
// functions in one batch dropped the old image's records between the batch's preparations: the indices it had already
// noted moved, so it patched one function twice and left another one out.

#include "tests/flow/flow_test_support.h"

#include <array>
#include <cstring>

namespace {

using namespace ce::flow;

constexpr size_t kFunctions = 3;
constexpr size_t kFunctionBytes = 64;

template <int kIndex>
int Detour() {
    return 1000 + kIndex;
}

using Function = int (*)();
using InstallBatch = size_t (*)(void* const*, void* const*, void**, bool*, size_t, void*);

// The functions of a DLL that comes and goes; each returns its number.
class ReloadedImage {
public:
    ReloadedImage()
        : base_(static_cast<unsigned char*>(
              VirtualAlloc(nullptr, kFunctions * kFunctionBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE))) {}
    // Left mapped: CE's trampolines and records may still name it.
    ~ReloadedImage() = default;
    ReloadedImage(const ReloadedImage&) = delete;
    ReloadedImage& operator=(const ReloadedImage&) = delete;

    bool Mapped() const { return base_ != nullptr; }
    void* Base() const { return base_; }
    static constexpr size_t Size() { return kFunctions * kFunctionBytes; }
    void* At(size_t index) const { return base_ + index * kFunctionBytes; }
    int Call(size_t index) const { return reinterpret_cast<Function>(At(index))(); }

    void Load() const {
        for (size_t index = 0; index < kFunctions; ++index) {
            auto* code = static_cast<unsigned char*>(At(index));
            std::memset(code, 0x90, kFunctionBytes);
            const int number = static_cast<int>(index) + 1;
            code[0] = 0xB8;  // mov eax, number
            std::memcpy(code + 1, &number, sizeof(number));
            code[kFunctionBytes - 1] = 0xC3;
        }
        FlushInstructionCache(GetCurrentProcess(), base_, Size());
    }

private:
    unsigned char* base_;
};

TEST(FlowInlineHookReload, ABatchHooksEveryFunctionOfAReloadedImage) {
    FlowGame game(CurrentTestName());
    const HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    const auto install = reinterpret_cast<InstallBatch>(GetProcAddress(hook, "CEFlow_InstallInlineHookBatch"));
    const auto unloaded =
        reinterpret_cast<void (*)(const void*, size_t)>(GetProcAddress(hook, "CEFlow_NoteImageUnloaded"));
    const auto remove = reinterpret_cast<bool (*)(void*)>(GetProcAddress(hook, "CEFlow_RemoveInlineHook"));
    ASSERT_NE(install, nullptr);
    ASSERT_NE(unloaded, nullptr);
    ASSERT_NE(remove, nullptr);

    const ReloadedImage image;
    ASSERT_TRUE(image.Mapped());
    std::array<void*, kFunctions> targets{};
    for (size_t index = 0; index < kFunctions; ++index)
        targets[index] = image.At(index);
    const std::array<void*, kFunctions> detours = {reinterpret_cast<void*>(&Detour<0>), reinterpret_cast<void*>(&Detour<1>),
                                                   reinterpret_cast<void*>(&Detour<2>)};
    std::array<void*, kFunctions> trampolines{};
    std::array<bool, kFunctions> installed{};
    const auto expectHooked = [&](size_t index) {
        EXPECT_TRUE(installed[index]) << index;
        EXPECT_EQ(image.Call(index), 1000 + static_cast<int>(index));
        ASSERT_NE(trampolines[index], nullptr) << index;
        EXPECT_EQ(reinterpret_cast<Function>(trampolines[index])(), static_cast<int>(index) + 1);
    };

    for (int load = 0; load < 3; ++load) {
        SCOPED_TRACE(::testing::Message() << "load " << load);
        image.Load();
        EXPECT_EQ(install(targets.data(), detours.data(), trampolines.data(), installed.data(), kFunctions, nullptr),
                  kFunctions);
        for (size_t index = 0; index < kFunctions; ++index)
            expectHooked(index);
        unloaded(image.Base(), ReloadedImage::Size());
    }

    // The middle function changes between its preparation and the commit: only that one is given up.
    image.Load();
    EXPECT_EQ(install(targets.data(), detours.data(), trampolines.data(), installed.data(), kFunctions, targets[1]),
              kFunctions - 1);
    expectHooked(0);
    expectHooked(2);
    EXPECT_FALSE(installed[1]);
    EXPECT_EQ(trampolines[1], nullptr);
    EXPECT_NE(image.Call(1), 1001) << "never patched";

    // The records of the other two are still theirs.
    EXPECT_TRUE(remove(targets[0]));
    EXPECT_TRUE(remove(targets[2]));
    EXPECT_FALSE(remove(targets[1]));
    EXPECT_EQ(image.Call(0), 1);
    EXPECT_EQ(image.Call(2), 3);
}

}  // namespace
