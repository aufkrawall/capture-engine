#pragma once

// The hotspot of NVIDIA Blackwell cards (GeForce RTX 50). NVAPI no longer reports it there and LibreHardwareMonitor
// 0.9.6 leaves it out, but the chip still has the sensors: PawnIO's official, signed NVIDIA module (Nvidia.bin beside
// the library) reads their registers, read-only and for GB20x chips only. Like the CPU sensors this needs the PawnIO
// driver and an elevated process. Used by the sensor bridge only.

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ce::hardware_sensors {

inline constexpr size_t kHotspotChannelCount = 6;
using HotspotChannels = std::array<uint64_t, kHotspotChannelCount>;

struct PciAddress {
    uint32_t bus = 0;
    uint32_t device = 0;
    uint32_t function = 0;
};

// Why the hotspot is or is not read. Reported once per change, as a bridge notice.
enum class HotspotState : uint8_t {
    Unknown,
    Active,
    DriverMissing,
    NeedsElevation,
    ModuleMissing,
    ModuleRejected,
    AdapterUnknown,
    ReadFailed,
};

// The bridge protocol token of a state, and what the log says for a token (nullptr for an unknown one).
const char* HotspotStateToken(HotspotState state);
const char* DescribeHotspotToken(std::string_view token);

// The highest valid channel in degrees Celsius: bit 30 marks a valid channel, the low 16 bits hold 1/256 degree.
std::optional<float> DecodeHotspot(const HotspotChannels& raw);

// "/gpu-nvidia/<n>" -> n, LibreHardwareMonitor's index into NVAPI's list of physical GPUs. Nothing for other hardware.
std::optional<uint32_t> NvidiaAdapterIndex(std::string_view hardwareIdentifier);

// The hardware identifier of the GPU when `selectors` (one per policy::kMetrics entry) ask for nothing of any GPU but
// one card's hotspot read here. LibreHardwareMonitor's GPU part, whose every update runs all of its driver calls, can
// then stay off.
std::optional<std::string> HotspotOnlyHardware(std::span<const std::string> selectors);

// The operations on the driver and on NVAPI. OpenSystemHotspotBackend() binds the real ones, tests bind fakes.
struct HotspotBackend {
    // Opens the driver and loads the module; Active when it can be read.
    std::function<HotspotState()> open;
    // The PCI addresses of the NVIDIA GPUs in NVAPI's order.
    std::function<std::vector<PciAddress>()> adapters;
    std::function<bool(const PciAddress&, HotspotChannels&)> read;
};
HotspotBackend OpenSystemHotspotBackend(const std::filesystem::path& pluginDirectory);

class GpuHotspotReader {
public:
    explicit GpuHotspotReader(HotspotBackend backend);

    // The sensor identifier under which the hotspot of this GPU appears, also as an exact selector in config.ini.
    static std::string SensorIdentifier(const std::string& hardwareIdentifier);

    // The hotspot of the GPU with this LibreHardwareMonitor identifier. The driver is opened with the first NVIDIA GPU
    // asked for. A card that answered nothing for kPatience samples in a row is asked only every kRetryInterval-th
    // time: an older card never answers, a sleeping laptop GPU does so again once it wakes up.
    std::optional<float> Read(const std::string& hardwareIdentifier);

    // The state, once after every change.
    std::optional<HotspotState> TakeStateChange();

    static constexpr uint32_t kPatience = 3;
    static constexpr uint32_t kRetryInterval = 30;

private:
    struct Adapter {
        uint32_t failures = 0;
        uint32_t skipped = 0;
    };

    std::optional<float> Finish(HotspotState state, std::optional<float> value = std::nullopt);

    HotspotBackend backend_;
    HotspotState openState_ = HotspotState::Unknown;
    HotspotState state_ = HotspotState::Unknown;
    HotspotState reported_ = HotspotState::Unknown;
    std::vector<PciAddress> adapters_;
    std::unordered_map<uint32_t, Adapter> history_;
};

}  // namespace ce::hardware_sensors
