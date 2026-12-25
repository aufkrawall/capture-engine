// The Windows side of gpu_hotspot.h: the PawnIO driver's device interface and NVAPI's list of GPUs.

#include <windows.h>
#include <winioctl.h>

#include <cstring>
#include <fstream>
#include <iterator>

#include "gpu_hotspot.h"

namespace ce::hardware_sensors {
namespace {

constexpr wchar_t kModuleFileName[] = L"Nvidia.bin";
constexpr size_t kModuleMaximumBytes = 1024 * 1024;

// PawnIO's device contract (pawnio_um.h), the one LibreHardwareMonitor uses: one module per open handle; an execute
// request is a 32-byte function name followed by 64-bit arguments, and answers with 64-bit values.
constexpr wchar_t kPawnIoDevice[] = L"\\\\?\\GLOBALROOT\\Device\\PawnIO";
constexpr DWORD kPawnIoDeviceType = 41394;
constexpr DWORD kIoctlLoadBinary = CTL_CODE(kPawnIoDeviceType, 0x821, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kIoctlExecute = CTL_CODE(kPawnIoDeviceType, 0x841, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr char kReadThermalRegisters[] = "ioctl_read_thermal_registers";

struct ExecuteRequest {
    char function[32];
    uint64_t arguments[3];
};
static_assert(sizeof(ExecuteRequest) == 56);
static_assert(sizeof(kReadThermalRegisters) <= sizeof(ExecuteRequest::function));

class PawnIoModule {
public:
    PawnIoModule() = default;
    ~PawnIoModule() {
        Close();
    }
    PawnIoModule(const PawnIoModule&) = delete;
    PawnIoModule& operator=(const PawnIoModule&) = delete;

    HotspotState Open(const std::filesystem::path& modulePath) {
        std::ifstream file(modulePath, std::ios::binary);
        std::vector<char> blob((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (blob.empty() || blob.size() > kModuleMaximumBytes)
            return HotspotState::ModuleMissing;
        device_ = CreateFileW(kPawnIoDevice, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (device_ == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_ACCESS_DENIED ? HotspotState::NeedsElevation : HotspotState::DriverMissing;
        // The driver checks the module's signature itself, so a file someone replaced is refused here.
        DWORD returned = 0;
        if (!DeviceIoControl(device_, kIoctlLoadBinary, blob.data(), static_cast<DWORD>(blob.size()), nullptr, 0,
                             &returned, nullptr)) {
            Close();
            return HotspotState::ModuleRejected;
        }
        return HotspotState::Active;
    }

    bool Read(const PciAddress& address, HotspotChannels& channels) const {
        if (device_ == INVALID_HANDLE_VALUE)
            return false;
        ExecuteRequest request = {};
        std::memcpy(request.function, kReadThermalRegisters, sizeof(kReadThermalRegisters));
        request.arguments[0] = address.bus;
        request.arguments[1] = address.device;
        request.arguments[2] = address.function;
        DWORD returned = 0;
        return DeviceIoControl(device_, kIoctlExecute, &request, sizeof(request), channels.data(),
                               static_cast<DWORD>(sizeof(channels)), &returned, nullptr) &&
               returned == sizeof(channels);
    }

private:
    void Close() {
        if (device_ != INVALID_HANDLE_VALUE)
            CloseHandle(device_);
        device_ = INVALID_HANDLE_VALUE;
    }

    HANDLE device_ = INVALID_HANDLE_VALUE;
};

// LibreHardwareMonitor numbers "/gpu-nvidia/<n>" by this same enumeration, so the index matches also with several GPUs.
std::vector<PciAddress> NvidiaAdapters() {
    constexpr size_t kMaximumGpus = 64;  // NVAPI_MAX_PHYSICAL_GPUS
    constexpr uint32_t kInitialize = 0x0150E828;
    constexpr uint32_t kEnumPhysicalGpus = 0xE5AC921F;
    constexpr uint32_t kGetBusId = 0x1BE0B8E5;
    constexpr uint32_t kGetBusSlotId = 0x2A0A350F;
    using QueryInterface = void*(__cdecl*)(uint32_t);
    using Initialize = int(__cdecl*)();
    using EnumPhysicalGpus = int(__cdecl*)(void**, uint32_t*);
    using GetGpuNumber = int(__cdecl*)(void*, uint32_t*);

    // Never unloaded: LibreHardwareMonitor uses the same library in this process.
    const HMODULE module = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return {};
    const auto query = reinterpret_cast<QueryInterface>(
        reinterpret_cast<void*>(GetProcAddress(module, "nvapi_QueryInterface")));
    if (!query)
        return {};
    const auto initialize = reinterpret_cast<Initialize>(query(kInitialize));
    const auto enumerate = reinterpret_cast<EnumPhysicalGpus>(query(kEnumPhysicalGpus));
    const auto busId = reinterpret_cast<GetGpuNumber>(query(kGetBusId));
    const auto slotId = reinterpret_cast<GetGpuNumber>(query(kGetBusSlotId));
    void* gpus[kMaximumGpus] = {};
    uint32_t count = 0;
    if (!initialize || !enumerate || !busId || !slotId || initialize() != 0 || enumerate(gpus, &count) != 0)
        return {};

    std::vector<PciAddress> adapters;
    for (uint32_t index = 0; index < count && index < kMaximumGpus; ++index) {
        PciAddress address;
        // Without its address no later GPU can keep its index either; the reader reports the ones that are missing.
        if (busId(gpus[index], &address.bus) != 0 || slotId(gpus[index], &address.device) != 0)
            break;
        adapters.push_back(address);
    }
    return adapters;
}

}  // namespace

HotspotBackend OpenSystemHotspotBackend(const std::filesystem::path& pluginDirectory) {
    const auto module = std::make_shared<PawnIoModule>();
    HotspotBackend backend;
    backend.open = [module, path = pluginDirectory / kModuleFileName] { return module->Open(path); };
    backend.adapters = [] { return NvidiaAdapters(); };
    backend.read = [module](const PciAddress& address, HotspotChannels& channels) {
        return module->Read(address, channels);
    };
    return backend;
}

}  // namespace ce::hardware_sensors
