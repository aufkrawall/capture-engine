#include "gpu_hotspot.h"

#include "sensor_selection_policy.h"

#include <algorithm>
#include <charconv>
#include <utility>

namespace ce::hardware_sensors {
namespace {

constexpr uint64_t kChannelValid = 1ull << 30;
constexpr uint64_t kChannelValueMask = 0xFFFF;
constexpr float kChannelUnitsPerDegree = 256.0f;
constexpr std::string_view kNvidiaPrefix = "/gpu-nvidia/";
constexpr std::string_view kSensorSuffix = "/temperature/pawnio-hotspot";

struct StateText {
    HotspotState state;
    const char* token;
    const char* description;
};

constexpr StateText kStateTexts[] = {
    {HotspotState::Active, "HotspotActive", "read from the GPU's own sensors through PawnIO"},
    {HotspotState::DriverMissing, "HotspotDriverMissing",
     "this card's hotspot is read through the PawnIO driver, which is not installed"},
    {HotspotState::NeedsElevation, "HotspotNeedsElevation",
     "this card's hotspot is read through the PawnIO driver; enable the elevation service or start CaptureEngine as "
     "administrator"},
    {HotspotState::ModuleMissing, "HotspotModuleMissing", "Nvidia.bin is missing beside LibreHardwareMonitorLib.dll"},
    {HotspotState::ModuleRejected, "HotspotModuleRejected",
     "the installed PawnIO driver refused the NVIDIA module; a newer PawnIO may be needed"},
    {HotspotState::AdapterUnknown, "HotspotAdapterUnknown", "the PCI address of the GPU could not be determined"},
    {HotspotState::ReadFailed, "HotspotReadFailed", "this GPU has no readable hotspot sensor, or it is asleep"},
};

}  // namespace

const char* HotspotStateToken(HotspotState state) {
    for (const StateText& text : kStateTexts) {
        if (text.state == state)
            return text.token;
    }
    return "HotspotUnknown";
}

const char* DescribeHotspotToken(std::string_view token) {
    for (const StateText& text : kStateTexts) {
        if (token == text.token)
            return text.description;
    }
    return nullptr;
}

std::optional<float> DecodeHotspot(const HotspotChannels& raw) {
    std::optional<float> highest;
    for (const uint64_t channel : raw) {
        // A GPU that fell off the bus reads as all ones, which would otherwise count as valid.
        if (!(channel & kChannelValid) || (channel & 0xFFFFFFFFull) == 0xFFFFFFFFull)
            continue;
        const float value = static_cast<float>(channel & kChannelValueMask) / kChannelUnitsPerDegree;
        if (!highest || value > *highest)
            highest = value;
    }
    return highest;
}

std::optional<uint32_t> NvidiaAdapterIndex(std::string_view hardwareIdentifier) {
    if (hardwareIdentifier.size() <= kNvidiaPrefix.size() ||
        hardwareIdentifier.substr(0, kNvidiaPrefix.size()) != kNvidiaPrefix) {
        return std::nullopt;
    }
    const std::string_view digits = hardwareIdentifier.substr(kNvidiaPrefix.size());
    uint32_t index = 0;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), index);
    if (error != std::errc() || end != digits.data() + digits.size())
        return std::nullopt;
    return index;
}

std::optional<std::string> HotspotOnlyHardware(std::span<const std::string> selectors) {
    if (selectors.size() != policy::kMetricCount)
        return std::nullopt;
    for (size_t metric = 0; metric < selectors.size(); ++metric) {
        if (metric != policy::kGpuHotspotMetric && policy::kMetrics[metric].scope == policy::MetricScope::Gpu &&
            selectors[metric] != "off") {
            return std::nullopt;
        }
    }
    const std::string_view selector = selectors[policy::kGpuHotspotMetric];
    if (selector.size() <= kSensorSuffix.size() ||
        !policy::EqualsIgnoreCase(selector.substr(selector.size() - kSensorSuffix.size()), kSensorSuffix)) {
        return std::nullopt;
    }
    std::string hardware(selector.substr(0, selector.size() - kSensorSuffix.size()));
    return NvidiaAdapterIndex(hardware) ? std::optional<std::string>(std::move(hardware)) : std::nullopt;
}

GpuHotspotReader::GpuHotspotReader(HotspotBackend backend) : backend_(std::move(backend)) {}

std::string GpuHotspotReader::SensorIdentifier(const std::string& hardwareIdentifier) {
    return hardwareIdentifier + std::string(kSensorSuffix);
}

std::optional<float> GpuHotspotReader::Finish(HotspotState state, std::optional<float> value) {
    state_ = state;
    return value;
}

std::optional<float> GpuHotspotReader::Read(const std::string& hardwareIdentifier) {
    const std::optional<uint32_t> index = NvidiaAdapterIndex(hardwareIdentifier);
    if (!index)
        return std::nullopt;
    if (openState_ == HotspotState::Unknown) {
        openState_ = backend_.open();
        if (openState_ == HotspotState::Active)
            adapters_ = backend_.adapters();
    }
    // Installing the driver or changing the elevation restarts the bridge, so a failed open stays failed.
    if (openState_ != HotspotState::Active)
        return Finish(openState_);
    if (*index >= adapters_.size())
        return Finish(HotspotState::AdapterUnknown);

    Adapter& adapter = history_[*index];
    if (adapter.failures >= kPatience && ++adapter.skipped < kRetryInterval)
        return std::nullopt;
    adapter.skipped = 0;
    HotspotChannels raw{};
    const std::optional<float> value =
        backend_.read(adapters_[*index], raw) ? DecodeHotspot(raw) : std::optional<float>();
    if (value) {
        adapter.failures = 0;
        return Finish(HotspotState::Active, value);
    }
    adapter.failures = (std::min)(adapter.failures + 1, kPatience);
    return adapter.failures >= kPatience ? Finish(HotspotState::ReadFailed) : std::nullopt;
}

std::optional<HotspotState> GpuHotspotReader::TakeStateChange() {
    if (state_ == reported_)
        return std::nullopt;
    reported_ = state_;
    return state_;
}

}  // namespace ce::hardware_sensors
