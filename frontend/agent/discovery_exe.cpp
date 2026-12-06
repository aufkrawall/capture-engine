// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_exe.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// The bytes the PE test reads. Enough for the DOS header, every e_lfanew the linker actually writes, the "PE\0\0"
// signature and the machine field after it; a real image's headers start inside the first kilobyte.
constexpr size_t kPeHeadBytes = 1024;

// How deep below the install folder a candidate may sit. Three levels is where launchers put a game's binary -
// `Binaries\Win64`, `bin\x64`, `Support64` - and a fourth would put the walk into `Content`, `Paks` and `Movies`,
// which is where a large game keeps the most files and no executable.
constexpr size_t kMaxDepth = 3;

wchar_t FoldAscii(wchar_t value) {
    if (value >= L'A' && value <= L'Z')
        return static_cast<wchar_t>(value - L'A' + L'a');
    return value;
}

bool EqualsWithoutCase(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (FoldAscii(left[index]) != FoldAscii(right[index]))
            return false;
    }
    return true;
}

bool EndsWithoutCase(std::wstring_view text, std::wstring_view suffix) {
    if (suffix.size() > text.size())
        return false;
    return EqualsWithoutCase(text.substr(text.size() - suffix.size()), suffix);
}

// The four refused name shapes, each a wildcard the plan states. `*redist*` is a substring test; the other three are
// prefixes. Applied to a directory as well as to a file, because a folder with one of these names holds installers.
bool IsRefusedName(std::wstring_view name) {
    constexpr std::wstring_view kPrefixes[] = {L"unins", L"crash", L"dxsetup"};
    for (const std::wstring_view prefix : kPrefixes) {
        if (name.size() >= prefix.size() && EqualsWithoutCase(name.substr(0, prefix.size()), prefix))
            return true;
    }
    // `*redist*` without a substring search implementation: the needle scans once and every comparison is the same
    // case-folded ordinal test used everywhere else here.
    constexpr std::wstring_view kRedist = L"redist";
    if (name.size() < kRedist.size())
        return false;
    for (size_t start = 0; start + kRedist.size() <= name.size(); ++start) {
        if (EqualsWithoutCase(name.substr(start, kRedist.size()), kRedist))
            return true;
    }
    return false;
}

// A path component that would leave the folder a launcher named. Refused rather than normalized: a manifest naming
// `..\..\Windows\System32\cmd.exe` is a manifest this unit does not follow, and normalizing it into a valid path would
// be the scan doing what the document asked.
bool EscapesFolder(std::wstring_view relative) {
    if (relative.empty())
        return true;
    if (relative.size() >= 2 && relative[1] == L':')
        return true;  // a drive-lettered path
    if (relative[0] == L'\\' || relative[0] == L'/')
        return true;  // rooted
    size_t start = 0;
    while (start <= relative.size()) {
        const size_t end = relative.find_first_of(L"\\/", start);
        const std::wstring_view component =
            relative.substr(start, end == std::wstring_view::npos ? std::wstring_view::npos : end - start);
        if (component == L"..")
            return true;
        if (end == std::wstring_view::npos)
            break;
        start = end + 1;
    }
    return false;
}

std::wstring Join(const std::wstring& folder, std::wstring_view relative) {
    std::wstring path = folder;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/')
        path.push_back(L'\\');
    for (const wchar_t character : relative)
        path.push_back(character == L'/' ? L'\\' : character);
    return path;
}

// The relative text a manifest's executable turns into: forward slashes become backslashes and a leading separator a
// store sometimes writes is dropped, so the same name compares equal however the store spelled it.
std::wstring NormalizeRelative(std::wstring_view value) {
    std::wstring out;
    out.reserve(value.size());
    for (const wchar_t character : value)
        out.push_back(character == L'/' ? L'\\' : character);
    while (!out.empty() && (out.front() == L'\\'))
        out.erase(out.begin());
    return out;
}

struct Candidate {
    std::wstring path;       // absolute
    std::wstring name;       // the file name
    std::wstring relative;   // below the install folder
    uint64_t size = 0;
    bool support64 = false;  // the relative path has a Support64 component
};

// The ordinal tie-break: smaller path wins. It exists so two candidates of equal rank cannot make the answer depend on
// the order FindNextFileW happened to return, which differs between file systems and between runs on one.
bool PreferOrdinal(const Candidate& left, const Candidate& right) {
    return left.path < right.path;
}

const Candidate* Largest(const std::vector<Candidate>& candidates, const std::vector<size_t>& indices) {
    const Candidate* best = nullptr;
    for (const size_t index : indices) {
        const Candidate& candidate = candidates[index];
        if (best == nullptr || candidate.size > best->size ||
            (candidate.size == best->size && PreferOrdinal(candidate, *best)))
            best = &candidate;
    }
    return best;
}

}  // namespace

const char* ExeRuleName(ExeRule rule) {
    switch (rule) {
        case ExeRule::None:
            return "none";
        case ExeRule::ManifestName:
            return "manifest";
        case ExeRule::Shipping:
            return "shipping";
        case ExeRule::Support64:
            return "support64";
        case ExeRule::LargestImage:
            return "largest image";
    }
    return "unknown";
}

bool LooksLikePeImage(std::string_view image_head) {
    if (image_head.size() < 0x40)
        return false;
    if (image_head[0] != 'M' || image_head[1] != 'Z')
        return false;
    const auto* dos = reinterpret_cast<const unsigned char*>(image_head.data());
    const uint32_t lfanew = static_cast<uint32_t>(dos[0x3c]) | (static_cast<uint32_t>(dos[0x3d]) << 8) |
                            (static_cast<uint32_t>(dos[0x3e]) << 16) | (static_cast<uint32_t>(dos[0x3f]) << 24);
    // The signature has to be inside the bytes that were read; a header that points past them is not verified as a
    // PE, which is the conservative answer for the last-resort rule.
    if (lfanew < 0x40 || static_cast<size_t>(lfanew) + 4 > image_head.size())
        return false;
    return image_head[lfanew] == 'P' && image_head[lfanew + 1] == 'E' && image_head[lfanew + 2] == '\0' &&
           image_head[lfanew + 3] == '\0';
}

ExeChoice ChooseGameExecutable(const std::wstring& install_folder, std::wstring_view manifest_exe,
                               DiscoveryAccess& access, DiscoveryLimiter& limiter) {
    ExeChoice choice;
    if (install_folder.empty()) {
        choice.reason = "the launcher named no install folder";
        return choice;
    }

    // The walk: a queue of folders with their depth, so recursion cannot run away with the stack, and every step
    // spends a directory from the budget before it lists anything.
    struct Pending {
        std::wstring path;
        std::wstring relative;
        size_t depth = 0;
    };
    std::vector<Pending> queue{Pending{install_folder, {}, 0}};
    std::vector<Candidate> candidates;
    const AntiCheatMarker* marker = nullptr;
    std::wstring marker_name;

    for (size_t index = 0; index < queue.size(); ++index) {
        if (!limiter.TakeDirectory())
            break;
        const Pending current = queue[index];
        ++choice.directories;
        std::vector<DiscoveryEntry> entries;
        // A folder that cannot be listed is an ordinary outcome - a game folder inside another user's profile, a
        // library that was moved - and the walk continues with the folders it can read. The install folder itself is
        // the one exception: a caller reports that as a game whose folder moved, not as a folder without an executable.
        if (!access.ListDirectory(current.path, entries)) {
            if (index == 0)
                choice.folder_readable = false;
            continue;
        }
        if (!limiter.TakeEntries(entries.size()))
            break;
        for (const DiscoveryEntry& entry : entries) {
            // A reparse point is reported and then left alone: not descended into, not chosen, not even named in a
            // reason. That is the one rule that keeps the walk inside the folder a launcher named.
            if (entry.reparse)
                continue;
            if (IsRefusedName(entry.name))
                continue;
            const std::wstring relative = current.relative.empty() ? entry.name : current.relative + L"\\" + entry.name;
            if (entry.directory) {
                // A marker is a name the vendor installs, so a folder can be one; the table decides whether this name
                // is a folder entry.
                if (marker == nullptr) {
                    if (const AntiCheatMarker* found = FindAntiCheatMarker(entry.name, true); found != nullptr) {
                        marker = found;
                        marker_name = entry.name;
                    }
                }
                if (current.depth >= kMaxDepth)
                    continue;
                queue.push_back(Pending{Join(current.path, entry.name), relative, current.depth + 1});
                continue;
            }
            if (marker == nullptr) {
                if (const AntiCheatMarker* found = FindAntiCheatMarker(entry.name, false); found != nullptr) {
                    marker = found;
                    marker_name = entry.name;
                }
            }
            if (!EndsWithoutCase(entry.name, L".exe"))
                continue;
            Candidate candidate;
            candidate.path = Join(current.path, entry.name);
            candidate.name = entry.name;
            candidate.relative = relative;
            candidate.size = entry.size;
            // `Support64` as any component of the relative path, which is how Blizzard's own layout spells it
            // (`Support64\HeroesOfTheStorm_x64.exe`) and how the plan states the rule.
            size_t start = 0;
            while (start <= relative.size()) {
                const size_t end = relative.find(L'\\', start);
                const std::wstring_view component =
                    relative.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
                if (EqualsWithoutCase(component, L"Support64")) {
                    candidate.support64 = true;
                    break;
                }
                if (end == std::wstring::npos)
                    break;
                start = end + 1;
            }
            candidates.push_back(std::move(candidate));
        }
        if (!limiter.Continue())
            break;
    }

    choice.marker = marker;
    choice.marker_name = marker_name;
    choice.candidates = candidates.size();
    if (choice.candidates == 0) {
        if (!choice.folder_readable)
            choice.reason = "the install folder could not be listed";
        else
            choice.reason = limiter.reason() == LimitReason::None ? "the install folder holds no executable"
                                                                 : "the scan stopped before the walk finished";
        return choice;
    }

    // 1. The launcher's own answer. It is honoured only when it is a candidate this walk found, which means it is a
    // real file, inside the folder, within the depth limit and not one of the refused names.
    const std::wstring named = NormalizeRelative(manifest_exe);
    if (!named.empty() && !EscapesFolder(named)) {
        for (const Candidate& candidate : candidates) {
            if (EqualsWithoutCase(candidate.relative, named)) {
                choice.rule = ExeRule::ManifestName;
                choice.path = candidate.path;
                return choice;
            }
        }
    }

    std::vector<size_t> shipping;
    std::vector<size_t> support64;
    for (size_t index = 0; index < candidates.size(); ++index) {
        if (EndsWithoutCase(candidates[index].name, L"-Win64-Shipping.exe"))
            shipping.push_back(index);
        else if (candidates[index].support64 && EndsWithoutCase(candidates[index].name, L"_x64.exe"))
            support64.push_back(index);
    }
    if (const Candidate* best = Largest(candidates, shipping); best != nullptr) {
        choice.rule = ExeRule::Shipping;
        choice.path = best->path;
        return choice;
    }
    if (const Candidate* best = Largest(candidates, support64); best != nullptr) {
        choice.rule = ExeRule::Support64;
        choice.path = best->path;
        return choice;
    }

    // 4. The largest image. Sizes descend and ties go to the ordinal winner, so the first file that carries a PE
    // signature is the answer; the signature read is charged to the file budget like any other read.
    std::vector<size_t> by_size(candidates.size());
    for (size_t index = 0; index < by_size.size(); ++index)
        by_size[index] = index;
    std::sort(by_size.begin(), by_size.end(), [&candidates](size_t left, size_t right) {
        if (candidates[left].size != candidates[right].size)
            return candidates[left].size > candidates[right].size;
        return candidates[left].path < candidates[right].path;
    });
    for (const size_t index : by_size) {
        if (!limiter.TakeFile())
            break;
        std::string head;
        // A file that cannot be read is passed over rather than ending the walk: a locked executable is a game that
        // moved on, not a scan that failed.
        if (access.ReadFilePrefix(candidates[index].path, kPeHeadBytes, head) != DiscoveryRead::Ok)
            continue;
        if (!LooksLikePeImage(head))
            continue;
        choice.rule = ExeRule::LargestImage;
        choice.path = candidates[index].path;
        return choice;
    }
    choice.reason = limiter.reason() == LimitReason::None ? "no candidate in the install folder carries a PE signature"
                                                         : "the scan stopped before a candidate could be read";
    return choice;
}

}  // namespace ce::frontend::agent
