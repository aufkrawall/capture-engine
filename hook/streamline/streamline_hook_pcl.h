#pragma once

#include "hook/streamline/streamline_feature_retry_policy.h"
#include <cstddef>

bool MaybeHookPCLSetMarker(void*& function, bool fallbackToReturnedWrapper);
bool IsPCLSetMarkerHookReady();
bool IsPCLSetMarkerHookComplete();
void LogPCLFeatureLookupOutcome(void* originalTarget, void* returnedTarget, bool hookReady);
void LogPCLProactiveFeatureHookGap(void* target);
void LogPCLFeatureResolutionAttempt(const char* interposerSource, const void* interposerModule, int result,
                                    void* markerFunction, bool teardownObserved, bool inLoadedModule,
                                    const char* ownerPath, int unavailableQueries, bool hooked);
ce::streamline_runtime_policy::CoResidentPclResult TryResolvePCLViaCoResidentInterposers(
    const void* primaryInterposer, const void* const* pinnedModules, size_t pinnedCount);
bool InvalidatePCLFeatureHookForModule(const void* moduleBase, size_t moduleSizeBytes,
                                       const char* moduleBaseName);
void ResetPCLLatencyCapture();
bool TryResolvePCLFeatureHook(bool proactiveScan = false);
