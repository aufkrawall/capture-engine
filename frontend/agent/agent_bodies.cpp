// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_bodies.h"

#include <utility>

#include "frontend/agent/agent_discovery_ops.h"
#include "frontend/agent/agent_file_ops.h"
#include "frontend/agent/agent_launch.h"
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_probe_media.h"
#include "frontend/agent/agent_thumbnail.h"
#include "frontend/agent/agent_windows.h"

namespace ce::frontend::agent {
namespace {

// Every body admits the same folders: each gets its own copy of the roots, so the admission it was given holds for the
// whole session.
AgentFileOpsOptions FileOptions(const AgentBodiesOptions& options) {
    AgentFileOpsOptions file = AgentFileOpsDefaults(options.roots);
    file.log = options.log;
    return file;
}

AgentMediaSegmentOptions SegmentOptions(const AgentBodiesOptions& options) {
    AgentMediaSegmentOptions segment;
    segment.roots = options.roots;
    segment.log = options.log;
    return segment;
}

AgentProbeMediaOptions ProbeOptions(const AgentBodiesOptions& options) {
    AgentProbeMediaOptions probe;
    probe.roots = options.roots;
    probe.log = options.log;
    return probe;
}

AgentThumbnailOptions ThumbnailOptions(const AgentBodiesOptions& options) {
    AgentThumbnailOptions thumbnail = AgentThumbnailDefaults(options.roots);
    thumbnail.log = options.log;
    return thumbnail;
}

DiscoveryScanOptions ScanOptions(const AgentBodiesOptions& options) {
    DiscoveryScanOptions scan;
    scan.stop_requested = options.parent_exited;
    scan.log = options.log;
    return scan;
}

AgentDiscoveryOpsOptions DiscoveryOptions(const AgentBodiesOptions& options) {
    AgentDiscoveryOpsOptions discovery;
    discovery.log = options.log;
    return discovery;
}

AgentLaunchOptions LaunchOptions(const AgentBodiesOptions& options) {
    AgentLaunchOptions launch = AgentLaunchDefaults();
    launch.log = options.log;
    return launch;
}

AgentWindowOpsOptions WindowOptions(const AgentBodiesOptions& options) {
    AgentWindowOpsOptions windows = AgentWindowDefaults(options.parent);
    windows.log = options.log;
    return windows;
}

}  // namespace

struct AgentBodies::Set {
    explicit Set(const AgentBodiesOptions& options)
        : files(FileOptions(options)),
          segments(SegmentOptions(options)),
          probe(ProbeOptions(options)),
          thumbnails(ThumbnailOptions(options)),
          discovery_cache(discovery_access, ScanOptions(options)),
          discovery_limiter(DiscoveryBudget{}, options.parent_exited, {}),
          discovery(discovery_access, discovery_cache, discovery_limiter, DiscoveryOptions(options)),
          launch(LaunchOptions(options)),
          windows(WindowOptions(options)) {}

    AgentFileOps files;
    // Re-muxes a time range into the fragmented MP4 the Library's player appends, into the product's own cache folder
    // under %LOCALAPPDATA% and never into a recording's.
    AgentMediaSegment segments;
    // What a recording holds. The player needs its duration before it can ask for the first segment.
    AgentProbeMedia probe;
    AgentThumbnail thumbnails;
    // Unconfined by the roots: this process is the desktop user, so a game folder it lists is that person's own read, and
    // find_game_executable describes a folder the picker just returned. The walk itself is the bound: three levels, no
    // reparse point followed, and the budget.
    Win32DiscoveryAccess discovery_access;
    DiscoveryCache discovery_cache;
    DiscoveryLimiter discovery_limiter;
    AgentDiscoveryOps discovery;
    AgentLaunch launch;
    AgentWindowOps windows;
};

AgentBodies::AgentBodies(const AgentBodiesOptions& options) : set_(std::make_unique<Set>(options)) {}

AgentBodies::~AgentBodies() = default;

void AgentBodies::Install(AgentService& service) {
    set_->files.Install(service);
    set_->segments.Install(service);
    set_->probe.Install(service);
    set_->thumbnails.Install(service);
    set_->discovery.Install(service);
    set_->launch.Install(service);
    set_->windows.Install(service);
}

}  // namespace ce::frontend::agent
