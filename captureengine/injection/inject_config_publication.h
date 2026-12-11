#pragma once

#include <windows.h>

#include <string>

#include "common/platform/process_identity.h"

struct AppConfig;
struct DiscoveryInfo;
struct SharedMemoryLayout;

ce::process::ProcessIdentityResult GetProcessIdentityFromPID(DWORD pid);
std::string GetProcessNameFromPID(DWORD pid);
std::string GetProcessPathFromPID(DWORD pid);
void ClearPublicationTarget();
// `packageDir` (active code page) is the role's package directory; the benchmark folder resolves from it.
void SetPublicationBaseConfig(const std::string& configPath, const AppConfig& baseConfig,
                              const std::string& packageDir);
// Joins the background profile-prewarm worker SetPublicationBaseConfig starts.
// Safe to call without a prior SetPublicationBaseConfig, and idempotent. The next
// SetPublicationBaseConfig (a later run of the role in this process) starts a new one.
void StopPublicationWarmup();
// Whether the prewarm worker exists (tests).
bool PublicationWarmupRunningForTesting();
void PublishResolvedConfig(SharedMemoryLayout* sharedMemory, const char* reason);
// Whether the session about to start is a live stream. The hook paces capture at the published rate, and a stream may
// run at a lower one than a recording: this publishes the matching cadence, and every later publication keeps it.
void SetPublicationStreamOutput(SharedMemoryLayout* sharedMemory, bool stream);
void PublishResolvedConfigForTarget(SharedMemoryLayout* sharedMemory, const std::string& targetProcessName,
                                    const char* reason);
void PublishResolvedConfigForTarget(SharedMemoryLayout* sharedMemory, const std::string& targetProcessName,
                                    const std::string& targetProcessPath, const char* reason);
bool TogglePublishedOverlayVisibility(SharedMemoryLayout* sharedMemory);
bool PopulateWhitelistCache(DiscoveryInfo* discovery, const AppConfig& config);
void ResetWhitelistCache(DiscoveryInfo* discovery);
