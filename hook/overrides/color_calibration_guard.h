#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

// `[Graphics] keep_color_calibration`: a gamma ramp is a property of the monitor, not of the game's
// picture, and Windows documents its interaction with a loaded calibration (MHC2 profile) as
// undefined. With the option on, the game's ramp writes are answered with success and dropped.
//
// Every user-mode route ends in one of three functions: GDI SetDeviceGammaRamp, D3DKMTSetGammaRamp
// (d3d9.dll, d3d8.dll and ddraw.dll) and D3DKMTAdjustFullscreenGamma (dxgi.dll).
namespace ce::color_calibration_guard {

// The first process-local resolved value is latched on the hook thread; later host-active-profile
// changes are not inputs. Detours read only `keep()`.
class ProcessCalibrationSetting {
public:
    bool ResolveLocalProfile(bool keep) {
        if (resolved_) {
            return false;
        }
        resolved_ = true;
        return Store(keep);
    }

    bool keep() const {
        return keep_.load(std::memory_order_acquire);
    }

private:
    bool Store(bool keep) {
        return keep_.exchange(keep, std::memory_order_acq_rel) != keep;
    }

    std::atomic<bool> keep_{false};
    bool resolved_ = false;
};

enum class CalibrationRouteKind {
    kSetDeviceGammaRamp,
    kD3DKMTSetGammaRamp,
    kD3DKMTAdjustFullscreenGamma,
};

inline bool IsCalibrationRouteAllowed(CalibrationRouteKind kind, bool skipD3DKMT) {
    return kind == CalibrationRouteKind::kSetDeviceGammaRamp || !skipD3DKMT;
}

enum class CalibrationRouteInstallState {
    kPending,
    kInstalled,
    kUnavailable,
};

// A refused patch is transient and stays pending. Only a missing/policy-skipped export or a
// successful install removes a route from later batches.
template <size_t Capacity>
class CalibrationRouteRetry {
    static_assert(Capacity > 0);

public:
    bool NeedsAttempt() const {
        for (size_t route = 0; route < Capacity; ++route) {
            if (ShouldAttempt(route)) {
                return true;
            }
        }
        return false;
    }

    bool ShouldAttempt(size_t route) const {
        return route < Capacity && states_[route] == CalibrationRouteInstallState::kPending;
    }

    void MarkInstalled(size_t route) {
        if (route < Capacity) {
            states_[route] = CalibrationRouteInstallState::kInstalled;
        }
    }

    void MarkUnavailable(size_t route) {
        if (route < Capacity) {
            states_[route] = CalibrationRouteInstallState::kUnavailable;
        }
    }

private:
    CalibrationRouteInstallState states_[Capacity] = {};
};

// Hook-thread pass: follows this process's option and retries each permitted route until it is
// installed. A process that never turns it on is never patched.
void Service();

// Whether a 3x256 ramp leaves colours as they are, for the log: a linear ramp from a game that only
// "initializes" gamma still replaces a calibration. One 8-bit step of tolerance covers both usual
// spellings (i * 256 and i * 257).
inline bool IsLinearRamp(const uint16_t* ramp) {
    for (size_t channel = 0; channel < 3; ++channel) {
        for (int i = 0; i < 256; ++i) {
            if (std::abs(static_cast<int>(ramp[channel * 256 + static_cast<size_t>(i)]) - i * 257) > 257) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace ce::color_calibration_guard
