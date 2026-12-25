#pragma once

#include <chrono>
#include <cstdint>

namespace ce::test_support {

// The one limit for waiting on something that has to happen. It ends a hang and is no expectation about speed: a healthy
// wait returns as soon as its event is there, while a computer that is busy with other work can delay a thread by many
// seconds. Limits of 3 to 20 seconds failed tests whose code was fine. Never use it for a wait that is meant to expire.
inline constexpr uint32_t kHangLimitMs = 300'000;
inline constexpr std::chrono::milliseconds kHangLimit{kHangLimitMs};

}  // namespace ce::test_support
