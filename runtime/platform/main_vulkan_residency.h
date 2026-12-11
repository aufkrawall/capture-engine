#pragma once

// Controller-side ownership of the CaptureEngine Vulkan implicit-layer
// registration. Split out of main_internal.h to keep that header inside the
// project's file-size ceiling.

#include <filesystem>

#include "common/logging/logging.h"
#include "common/graphics/vulkan_layer_registration.h"
#include "common/graphics/vulkan_layer_target_list.h"
#include "common/platform/package_module.h"

// The layer manifest and DLL are in the package: cengine.dll's folder, wherever the client executable lives.
inline ce::vulkan_layer::RegistrationPlan BuildControllerVulkanRegistrationPlan() {
    const std::filesystem::path baseDir(ce::package::PackageDirectory());
    if (baseDir.empty()) {
        LogError("[Controller] Failed to resolve the package directory for Vulkan layer registration");
        return {};
    }

    return ce::vulkan_layer::BuildRegistrationPlan(baseDir, ce::vulkan_layer::RegistrationMode::Auto,
                                                   ce::vulkan_layer::IsCurrentProcessElevated());
}

// The Vulkan implicit-layer registration is deliberately RESIDENT, not scoped to
// this process. The Vulkan loader composes a process's layer chain exactly once,
// inside vkCreateInstance, from the ImplicitLayers key as it reads at that
// moment. A registration torn down on controller exit therefore makes late
// injection structurally impossible for Vulkan: a title launched while
// CaptureEngine is not running never gets VK_LAYER_CE_overlay.dll into its
// chain, and no later injection can add one, because CE's whole Vulkan
// present/overlay path lives in that layer DLL rather than in the injected hook.
// Session logs/20260818_224257 (Strange Brigade Vulkan, CE started second) shows
// the consequence: no vulkan_layer*.log at all, no Vulkan ownership claim, and
// the hook falling through to the D3D path with no overlay.
//
// Residency does not put CE into every Vulkan application: the layer declines
// at vkNegotiateLoaderLayerInterfaceVersion in any process that is not an
// injection target - by the running host's whitelist, or, with no host, by the
// whitelist the injector persisted in HKCU\Software\CaptureEngine - so the loader leaves it
// out of that instance and unloads it (common/graphics/vulkan_layer_target_list.h).
// A whitelisted title started before CaptureEngine keeps the layer resident and
// dormant; when a host appears, the injector signals the per-PID Vulkan
// reactivation event and the layer late-initializes the overlay on its next
// present. This is also how every
// other resident Vulkan overlay on this system is registered (Steam, OBS, RTSS,
// EOS). `DISABLE_CE_VULKAN_LAYER=1` disables it per app, and
// `layer_register.exe --unregister` removes it entirely.
class VulkanLayerResidency {
public:
    explicit VulkanLayerResidency(bool hasInjectableTargets = true) : plan_(BuildControllerVulkanRegistrationPlan()) {
        Sync(hasInjectableTargets, "startup");
    }

    // Registers the resident implicit layer when at least one injectable target
    // is configured, or prunes CE-owned registrations when the configuration has
    // no injectable targets at all (e.g. a pure WGC/non-injected setup). Once
    // registered for a whitelisted setup, there is no shutdown teardown so late
    // injection still works across controller restarts.
    void Sync(bool hasInjectableTargets, const char* reason = "config reload") {
        if (hasInjectableTargets) {
            syncedOnce_ = true;
            if (active_)
                return;
            ce::vulkan_layer::LogRegistrationPlan(plan_);
            // Prune only superseded CE entries (previous install directories, wrong
            // HKLM registry view, manifests no longer on disk) while leaving this
            // instance's own entries in place, so the live registration is never
            // momentarily absent for a title starting right now. The shared HKCU key
            // holds both architectures' live entries (BuildRepairScopes).
            if (!ce::vulkan_layer::RepairOwnedRegistrations(plan_)) {
                LogWarn("[Controller] Vulkan layer registration repair was incomplete");
            }
            active_ = ce::vulkan_layer::ApplyRegistrationPlan(plan_, true);
            if (!active_) {
                LogError("[Controller] Vulkan layer registration failed");
            } else {
                LogInfo(
                    "[Controller] Vulkan layer registration is resident (%s); it survives this process so Vulkan "
                    "titles started before CaptureEngine can still be injected late",
                    reason ? reason : "unknown");
            }
            return;
        }

        const bool wasActive = active_;
        if (!ce::vulkan_layer::RemoveAllOwnedRegistrations(plan_.processElevated)) {
            LogWarn("[Controller] Vulkan layer unregistration was incomplete while no injectable targets are configured");
        }
        ce::vulkan_layer_targets::DeletePersistedTargetList();
        active_ = false;
        if (wasActive || !syncedOnce_) {
            LogInfo("[Controller] No injectable targets configured (%s); Vulkan implicit layer left unregistered",
                    reason ? reason : "unknown");
        }
        syncedOnce_ = true;
    }

    // Direct --launch starts an injected game even when config.ini has no
    // persistent whitelist entries, so ensure the implicit layer is registered
    // before spawning the target process.
    void EnsureRegisteredForLaunch() {
        Sync(true, "launch");
    }

    bool IsActive() const {
        return active_;
    }

private:
    ce::vulkan_layer::RegistrationPlan plan_;
    bool active_ = false;
    bool syncedOnce_ = false;
};
