#pragma once

#include "hook/streamline/streamline_feature_retry_policy.h"
#include <cstddef>

bool MaybeHookPCLSetMarker(void*& function, bool fallbackToReturnedWrapper);
// The same call under its Streamline 2.0-2.2 name, served by the Reflex feature.
bool MaybeHookReflexSetMarker(void*& function, bool fallbackToReturnedWrapper);
bool TryResolveReflexSetMarkerHook();
void LogReflexMarkerLookupOutcome(void* originalTarget, void* returnedTarget, bool hookReady);
bool IsPCLSetMarkerHookReady();
bool IsPCLSetMarkerHookComplete();
void LogPCLFeatureLookupOutcome(void* originalTarget, void* returnedTarget, bool hookReady);
void LogPCLProactiveFeatureHookGap(void* target);
void LogPCLFeatureResolutionAttempt(const char* interposerSource, const void* interposerModule, int result,
                                    void* markerFunction, bool teardownObserved, bool inLoadedModule,
                                    const char* ownerPath, int unavailableQueries, bool hooked);
ce::streamline_runtime_policy::CoResidentPclResult TryResolvePCLViaCoResidentInterposers(
    const void* primaryInterposer, const void* const* pinnedModules, size_t pinnedCount);
// Returns how many of the two marker hooks lived in the unloaded module.
int InvalidateMarkerHooksForModule(const void* moduleBase, size_t moduleSizeBytes, const char* moduleBaseName);
void ResetPCLLatencyCapture();
bool TryResolvePCLFeatureHook(bool proactiveScan = false);
