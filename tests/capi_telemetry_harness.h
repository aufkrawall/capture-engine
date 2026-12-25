// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Shared fixture of tests/test_capi_telemetry.cpp, tests/test_capi_target.cpp and tests/test_capi_hotkey_capture.cpp:
// a real engine over fake helper children and a scripted telemetry source, reached through the C ABI's test seam
// (runtime/api/capi_testing.h). Every reading and every target in these tests is what the test itself published, so
// nothing depends on a game, a disk, a clock or a helper process.

#include "engine_test_fakes.h"
#include "include/cengine/cengine.h"
#include "runtime/api/capi_testing.h"
#include "runtime/core/runtime_internal.h"
#include "runtime/core/runtime_telemetry.h"
#include "tests/hang_limit.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace capi_telemetry_test {

using namespace ce::engine;
namespace seam = ce::capi::testing;

constexpr uint32_t kWaitMs = ce::test_support::kHangLimitMs;   // upper bound only: every wait ends on an event
constexpr int kMaxEventReads = 4096;  // a runaway event stream fails the test instead of hanging it

// The sample the engine takes next, and the handshake that proves the publication carrying it is stored.
struct Script {
    std::mutex mutex;
    TelemetrySample sample;
    uint64_t generation = 0;   // bumped by every change of `sample`
    HANDLE settled = nullptr;  // auto-reset; set once the engine sampled the current generation twice
};

// Answers every sample with the script's current content. The second sample of a generation is what the test waits
// for: PublishStatus stores the sample right after this call returns, so a second call proves the first publication is
// already in the snapshot the C ABI reads.
class ScriptedTelemetry final : public TelemetrySource {
public:
    explicit ScriptedTelemetry(std::shared_ptr<Script> script) : script_(std::move(script)) {}

    void Sample(const AppConfig&, TelemetrySample& out) override {
        std::lock_guard<std::mutex> lock(script_->mutex);
        out = script_->sample;
        if (script_->generation != generation_) {
            generation_ = script_->generation;
            samples_ = 0;
            announced_ = false;
        }
        if (++samples_ >= 2 && !announced_) {
            announced_ = true;
            SetEvent(script_->settled);
        }
    }

private:
    std::shared_ptr<Script> script_;
    uint64_t generation_ = 0;
    uint32_t samples_ = 0;
    bool announced_ = false;
};

// Fixed settings: nothing polls, commits or changes during these tests.
class FakeSettings final : public SettingsSource {
public:
    FakeSettings() { config_.logLevel = LogLevel::Off; }  // no logger and no sensor helper
    const AppConfig& Current() const override { return config_; }
    std::optional<AppConfig> Poll() override { return std::nullopt; }
    uint32_t WaitMs() const override { return 5; }  // service often; every assertion still waits on an event

private:
    AppConfig config_;
};

// Reads `state` from the event stream, releasing every event it passes.
inline bool WaitForRuntimeState(ce_runtime_t* rt, int32_t state) {
    for (int reads = 0; reads < kMaxEventReads; ++reads) {
        const ce_event_t* event = nullptr;
        if (ce_runtime_next_event(rt, kWaitMs, &event) != CE_OK || !event)
            return false;
        const bool matched = event->type == CE_EVENT_RUNTIME_STATE && event->data.runtime.state == state;
        EXPECT_EQ(ce_runtime_release_event(rt, event), CE_OK);
        if (matched)
            return true;
    }
    return false;
}

// Copies a name into a snapshot's fixed field. The fields are wider than the ABI's, so a name that fits travels whole
// and the entry point under test applies the client's own cut.
inline void SetTargetName(char (&field)[kTargetNameLength], const std::string& text) {
    std::memset(field, 0, kTargetNameLength);
    const size_t length = (std::min)(text.size(), kTargetNameLength - 1);
    if (length > 0)
        std::memcpy(field, text.data(), length);
}

// A target sample with defaults a test overrides field by field. injected stays 0 unless a test sets it: the script
// carries what the test wrote, and only the production source knows that a published target is an injected one.
inline TargetSnapshot MakeTarget(uint32_t pid, const std::string& processName,
                                 const std::string& profileName = std::string()) {
    TargetSnapshot target;
    target.pid = pid;
    SetTargetName(target.processName, processName);
    SetTargetName(target.profileName, profileName);
    return target;
}

class CapiTelemetryTest : public ::testing::Test {
protected:
    void SetUp() override {
        script_ = std::make_shared<Script>();
        script_->settled = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ASSERT_NE(script_->settled, nullptr);
        children_ = std::make_shared<engine_test::ChildrenScript>();
        InstallEngine();
    }

    void TearDown() override {
        if (rt_) {
            ce_runtime_request_shutdown(rt_);
            ce_runtime_shutdown(rt_, kWaitMs);
            ce_runtime_destroy(rt_);
            rt_ = nullptr;
        }
        seam::SetRuntimeFactory({});
        if (script_ && script_->settled) {
            CloseHandle(script_->settled);
            script_->settled = nullptr;
        }
    }

    // Creates a runtime through the public entry point and waits for READY, which the engine announces only after its
    // first status publication, so that publication's readings are already stored.
    ce_runtime_t* CreateReady() {
        ce_runtime_desc_t desc{};
        EXPECT_EQ(ce_runtime_desc_init(&desc, sizeof(desc), CE_API_VERSION), CE_OK);
        desc.client_name = "capi-telemetry-test";
        // The engine asks the settings how long it may sleep only when it watches them; FakeSettings says 5 ms. Without
        // this every sample waited for the two-second idle pass, twice.
        desc.features |= CE_FEATURE_WATCH_SETTINGS;
        ce_runtime_t* rt = nullptr;
        EXPECT_EQ(ce_runtime_create(&desc, &rt), CE_OK);
        if (!rt)
            return nullptr;
        rt_ = rt;
        EXPECT_TRUE(WaitForRuntimeState(rt, CE_RUNTIME_READY));
        return rt;
    }

    // Publishes a new sample and returns once the engine stored the publication that carries it.
    void SetSample(const TelemetrySample& sample) {
        ASSERT_NE(script_->settled, nullptr);
        ResetEvent(script_->settled);
        {
            std::lock_guard<std::mutex> lock(script_->mutex);
            script_->sample = sample;
            ++script_->generation;
        }
        ASSERT_EQ(WaitForSingleObject(script_->settled, kWaitMs), WAIT_OBJECT_0);
    }

    // The full-extent status a client of this build reads.
    ce_status_info_t ReadStatus(ce_runtime_t* rt) {
        ce_status_info_t info{};
        info.struct_size = sizeof(info);
        EXPECT_EQ(ce_runtime_get_status(rt, &info), CE_OK);
        return info;
    }

    std::shared_ptr<Script> script_;
    std::shared_ptr<engine_test::ChildrenScript> children_;

private:
    void InstallEngine() {
        seam::SetRuntimeFactory([this](const RuntimeOptions& options, ce_status_t* status) {
            RuntimeParts parts;
            parts.options = options;
            auto script = script_;
            parts.makeTelemetry = [script]() { return std::make_unique<ScriptedTelemetry>(script); };
            auto childrenScript = children_;
            parts.makeChildren = [childrenScript](void (*)(), bool (*)()) {
                return std::unique_ptr<ce::runtime::HostChildren>(
                    std::make_unique<engine_test::FakeChildren>(childrenScript));
            };
            parts.settings = std::make_unique<FakeSettings>();
            // The keyboard hook is installed as far as the runtime is concerned, unless a test says otherwise: no unit
            // test installs a desktop-wide hook, and a capture begin is refused without one. Read when the runtime is
            // created, so a test sets it before its CreateReady().
            parts.hotkeyHookActive = [this]() { return hookActive_; };
            parts.capture = [](const std::string&, const std::string&, const std::string&) {
                return ce::runtime::ScreenshotCapture{true, {"C:\\shots\\a.png", "C:\\shots\\a.avif"}};
            };
            return RuntimeFactory::Assemble(std::move(parts), status);
        });
    }

    ce_runtime_t* rt_ = nullptr;

protected:
    bool hookActive_ = true;
};

}  // namespace capi_telemetry_test
