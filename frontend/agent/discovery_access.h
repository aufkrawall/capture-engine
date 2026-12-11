// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The only door the discovery scan uses to read the machine (plan slice 1C, item 7).
//
// The four parsers in this directory take bytes and a length and never open a file, so a caller decides which file it
// reads and with which privileges. This interface is that caller's own door, and it exists for the same two reasons
// the parsers do: the scan can then be driven over a synthetic machine - a temporary directory and a scripted
// registry - without touching the real one, and the production implementation is the single place a Win32 call, an
// access check or a reparse point is handled.
//
// Every method answers a status rather than throwing or leaving the caller to guess, because the scan's rule is that
// a place it cannot read is a line in the report and never an end to the scan. A directory a user's antivirus has
// locked, a registry key the process may not open and a product.db a store is rewriting mid-read are all ordinary
// outcomes here.
//
// Reads are capped at kMaxManifestBytes by the implementation before it allocates, and the parsers refuse the same
// cap again, so a file that grows between the check and the read is still refused rather than read. `ReadFilePrefix`
// is the separate, small read a PE header check needs: reading a 300 MB executable to look at its first four bytes
// would be the one place this unit abandoned its own cap.
//
// Reparse points are reported, never followed. A junction inside a game folder is the classic way to make a scan walk
// somewhere it was never pointed at, and the Windows directory enumeration only ever reports it as an entry - so
// `DiscoveryEntry::reparse` is set and no caller in this unit descends into one or chooses a file that is one.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_manifest.h"

namespace ce::frontend::agent {

// One entry of a directory listing, with the two facts the scan needs to decide about it: whether it is a directory,
// and whether it is a reparse point that must not be followed.
struct DiscoveryEntry {
    std::wstring name;
    bool directory = false;
    bool reparse = false;
    uint64_t size = 0;
};

// The outcome of one read. `Refused` covers a sharing violation and an access denial alike: the scan has no use for
// the difference, and the log line names what it was trying to read instead.
enum class DiscoveryRead : uint8_t {
    Ok = 0,
    Missing,
    TooLarge,  // over kMaxManifestBytes, refused before it was read
    Refused,   // the file exists and could not be read
};

// A stable name for the log and for a test's assertion; never NULL.
const char* DiscoveryReadName(DiscoveryRead read);

// The registry roots the launchers write to. Three rather than one per key, so the seam cannot be handed a hive it
// does not know and a test can script exactly the keys a reader asks for.
enum class DiscoveryHive : uint8_t {
    CurrentUser = 0,
    LocalMachine,
    ClassesRoot,
};

// The known folders the scan needs. ProgramData is where Epic and Battle.net keep their metadata, and LocalAppData
// where Epic's launcher of 2026 does; the Xbox package
// repository is reached through the registry, so it needs no folder of its own.
enum class DiscoveryFolder : uint8_t {
    ProgramData = 0,
    LocalAppData,
};

class DiscoveryAccess {
public:
    virtual ~DiscoveryAccess() = default;
    DiscoveryAccess() = default;
    DiscoveryAccess(const DiscoveryAccess&) = delete;
    DiscoveryAccess& operator=(const DiscoveryAccess&) = delete;

    // The entries of one directory, without "." and "..". False when the directory does not exist or cannot be
    // listed; a name inside it that cannot be read is not a failure of the listing.
    virtual bool ListDirectory(const std::wstring& path, std::vector<DiscoveryEntry>& entries) = 0;

    // The whole bytes of one file, refused when it is larger than kMaxManifestBytes. `path` is the file a caller
    // built from a launcher's metadata, never one a document named.
    virtual DiscoveryRead ReadFile(const std::wstring& path, std::string& bytes) = 0;

    // At most `count` bytes from the start of one file. Used only for the PE signature test, so a caller cannot read
    // a game's executable through it: the count is small and the read is not repeated.
    virtual DiscoveryRead ReadFilePrefix(const std::wstring& path, size_t count, std::string& bytes) = 0;

    // One registry value as text. False when the key or the value is absent, is not a string, or cannot be read.
    virtual bool ReadRegistryString(DiscoveryHive hive, std::wstring_view key, std::wstring_view name,
                                    std::wstring& value) = 0;

    // The subkey names of one registry key, in the order the registry reports them. False when the key does not exist
    // or cannot be read; an empty list with true means the key exists and has no subkeys.
    virtual bool ListRegistrySubkeys(DiscoveryHive hive, std::wstring_view key, std::vector<std::wstring>& names) = 0;

    // A known folder's path, or an empty string when this machine has no such folder.
    virtual std::wstring KnownFolder(DiscoveryFolder folder) = 0;
};

// The Win32 implementation: FindFirstFileW for listings (which reports the reparse attribute and the size), a
// size-checked CreateFileW/ReadFile for bytes, and RegOpenKeyExW/RegEnumKeyExW/RegQueryValueExW for the scripts the
// installers write.
class Win32DiscoveryAccess final : public DiscoveryAccess {
public:
    Win32DiscoveryAccess() = default;

    bool ListDirectory(const std::wstring& path, std::vector<DiscoveryEntry>& entries) override;
    DiscoveryRead ReadFile(const std::wstring& path, std::string& bytes) override;
    DiscoveryRead ReadFilePrefix(const std::wstring& path, size_t count, std::string& bytes) override;
    bool ReadRegistryString(DiscoveryHive hive, std::wstring_view key, std::wstring_view name,
                            std::wstring& value) override;
    bool ListRegistrySubkeys(DiscoveryHive hive, std::wstring_view key, std::vector<std::wstring>& names) override;
    std::wstring KnownFolder(DiscoveryFolder folder) override;
};

}  // namespace ce::frontend::agent
