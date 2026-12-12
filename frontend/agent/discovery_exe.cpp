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

// How many times larger another program has to be before the one a launcher names counts as its starter. Starters are
// a few hundred kilobytes beside games of tens of megabytes; tools beside a small engine stub (a Unity game's own
// executable is about 0.6 MB) stay well below the ratio.
constexpr uint64_t kStarterSizeRatio = 8;

// How far another build of the same game may differ in size from the chosen one, either way. The renderer builds of one
// game are within a few percent of each other (Strange Brigade's DX12 and Vulkan programs: 251.5 and 251.6 MB); a
// starter or a tool beside them is many times smaller.
constexpr uint64_t kVariantSizeRatio = 2;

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

// A folder that holds parts of a game and never the game: `<Name>_Data`, which every Unity game keeps beside its
// executable, and a name with a leading dot, by which tools hide what they ship along.
bool IsDataFolder(std::wstring_view name) {
    return EndsWithoutCase(name, L"_Data") || (!name.empty() && name.front() == L'.');
}

// Letters and digits only, folded, so "Mirror's Edge", "mirrors edge" and "MirrorsEdge" are one name.
std::wstring NameKey(std::wstring_view text) {
    std::wstring key;
    for (const wchar_t character : text) {
        const wchar_t folded = FoldAscii(character);
        if ((folded >= L'a' && folded <= L'z') || (folded >= L'0' && folded <= L'9') || folded > 0x7F)
            key.push_back(folded);
    }
    return key;
}

// The first letter of every word, which is how many games name their program ("Half-Life 2" -> "hl2").
std::wstring Initials(std::wstring_view text) {
    std::wstring initials;
    bool inside = false;
    for (const wchar_t character : text) {
        const bool letter = !NameKey(std::wstring_view(&character, 1)).empty();
        if (letter && !inside)
            initials.push_back(FoldAscii(character));
        inside = letter;
    }
    return initials;
}

// How much of the game's name a program's file name carries, in characters; 0 when it is not named after the game.
size_t NameMatch(std::wstring_view file_name, std::wstring_view game_name) {
    constexpr size_t kLeastSharedStart = 4;
    constexpr size_t kLeastInitials = 3;
    const std::wstring stem = NameKey(file_name.substr(0, file_name.find_last_of(L'.')));
    const std::wstring game = NameKey(game_name);
    if (stem.size() >= kLeastSharedStart && game.find(stem) != std::wstring::npos)
        return stem.size();
    size_t shared = 0;
    while (shared < stem.size() && shared < game.size() && stem[shared] == game[shared])
        ++shared;
    if (shared >= kLeastSharedStart)
        return shared;
    return stem.size() >= kLeastInitials && Initials(game_name).rfind(stem, 0) == 0 ? stem.size() : 0;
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

// `*-Win64-Shipping.exe`, the name Unreal's packager gives the game itself.
bool IsShippingName(std::wstring_view name) {
    return EndsWithoutCase(name, L"-Win64-Shipping.exe");
}

// The install folder's own name, which is the game's in every store's layout.
std::wstring FolderName(std::wstring_view folder) {
    while (!folder.empty() && (folder.back() == L'\\' || folder.back() == L'/'))
        folder.remove_suffix(1);
    const size_t separator = folder.find_last_of(L"\\/");
    return std::wstring(separator == std::wstring_view::npos ? folder : folder.substr(separator + 1));
}

struct Candidate {
    std::wstring path;       // absolute
    std::wstring name;       // the file name
    std::wstring relative;   // below the install folder
    uint64_t size = 0;
};

// The ordinal tie-break: smaller path wins. It exists so two candidates of equal rank cannot make the answer depend on
// the order FindNextFileW happened to return, which differs between file systems and between runs on one.
bool PreferOrdinal(const Candidate& left, const Candidate& right) {
    return left.path < right.path;
}

// The folder of a candidate below the install folder, empty for the install folder itself.
std::wstring_view ParentOf(std::wstring_view relative) {
    const size_t separator = relative.find_last_of(L'\\');
    return separator == std::wstring_view::npos ? std::wstring_view() : relative.substr(0, separator);
}

std::wstring StemOf(std::wstring_view file_name) {
    return std::wstring(file_name.substr(0, file_name.find_last_of(L'.')));
}

bool IsSeparator(wchar_t value) {
    return value == L'_' || value == L'-' || value == L' ' || value == L'.';
}

// Whether a cut at `index` falls between two words of `stem`: at either end, beside a separator, or where a lowercase
// letter meets an uppercase one ("Game|DX11"). Between two digits, or two capitals, is inside a word.
bool IsWordBoundary(std::wstring_view stem, size_t index) {
    if (index == 0 || index >= stem.size())
        return true;
    const wchar_t before = stem[index - 1];
    const wchar_t after = stem[index];
    const bool case_change = before >= L'a' && before <= L'z' && after >= L'A' && after <= L'Z';
    return IsSeparator(before) || IsSeparator(after) || case_change;
}

bool BoundaryInAll(const std::vector<std::wstring>& stems, size_t index, bool from_end) {
    for (const std::wstring& stem : stems) {
        if (!IsWordBoundary(stem, from_end ? stem.size() - index : index))
            return false;
    }
    return true;
}

// The part of each stem the others do not share, cut at word boundaries and trimmed of separators. When that leaves
// two labels alike (or more than one empty), every label is its whole stem instead, which always tells them apart.
std::vector<std::wstring> BuildLabels(const std::vector<std::wstring>& stems) {
    size_t shortest = stems.front().size();
    for (const std::wstring& stem : stems)
        shortest = (std::min)(shortest, stem.size());
    size_t prefix = 0;
    while (prefix < shortest) {
        bool same = true;
        for (const std::wstring& stem : stems)
            same = same && FoldAscii(stem[prefix]) == FoldAscii(stems.front()[prefix]);
        if (!same)
            break;
        ++prefix;
    }
    while (prefix > 0 && !BoundaryInAll(stems, prefix, false))
        --prefix;
    size_t suffix = 0;
    while (suffix < shortest - prefix) {
        bool same = true;
        for (const std::wstring& stem : stems)
            same = same && FoldAscii(stem[stem.size() - 1 - suffix]) ==
                               FoldAscii(stems.front()[stems.front().size() - 1 - suffix]);
        if (!same)
            break;
        ++suffix;
    }
    while (suffix > 0 && !BoundaryInAll(stems, suffix, true))
        --suffix;
    std::vector<std::wstring> labels;
    size_t empty = 0;
    for (const std::wstring& stem : stems) {
        std::wstring label = stem.substr(prefix, stem.size() - prefix - suffix);
        while (!label.empty() && IsSeparator(label.front()))
            label.erase(label.begin());
        while (!label.empty() && IsSeparator(label.back()))
            label.pop_back();
        empty += label.empty() ? 1 : 0;
        labels.push_back(std::move(label));
    }
    bool alike = empty > 1;
    for (size_t left = 0; left < labels.size() && !alike; ++left) {
        for (size_t right = left + 1; right < labels.size() && !alike; ++right)
            alike = !labels[left].empty() && NameKey(labels[left]) == NameKey(labels[right]);
    }
    return alike ? stems : labels;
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
        case ExeRule::GameName:
            return "game name";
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
            if (IsRefusedName(entry.name) || (entry.directory && IsDataFolder(entry.name)))
                continue;
            const std::wstring relative = current.relative.empty() ? entry.name : current.relative + L"\\" + entry.name;
            if (entry.directory) {
                if (current.depth >= kMaxDepth)
                    continue;
                queue.push_back(Pending{Join(current.path, entry.name), relative, current.depth + 1});
                continue;
            }
            if (!EndsWithoutCase(entry.name, L".exe"))
                continue;
            Candidate candidate;
            candidate.path = Join(current.path, entry.name);
            candidate.name = entry.name;
            candidate.relative = relative;
            candidate.size = entry.size;
            candidates.push_back(std::move(candidate));
        }
        if (!limiter.Continue())
            break;
    }

    choice.candidates = candidates.size();
    if (choice.candidates == 0) {
        if (!choice.folder_readable)
            choice.reason = "the install folder could not be listed";
        else
            choice.reason = limiter.reason() == LimitReason::None ? "the install folder holds no executable"
                                                                 : "the scan stopped before the walk finished";
        return choice;
    }

    // A file that cannot be read is passed over rather than ending the walk: a locked executable is a game that moved
    // on, not a scan that failed. The read is charged to the file budget like any other.
    const auto is_image = [&](const Candidate& candidate) {
        std::string head;
        return limiter.TakeFile() &&
               access.ReadFilePrefix(candidate.path, kPeHeadBytes, head) == DiscoveryRead::Ok && LooksLikePeImage(head);
    };
    // The other builds of the chosen program (see the header): same folder, named alike, comparable in size, a PE.
    const auto collect_variants = [&](const Candidate& chosen) {
        const std::wstring chosen_key = NameKey(StemOf(chosen.name));
        std::vector<const Candidate*> found;
        for (const Candidate& candidate : candidates) {
            if (&candidate == &chosen || !EqualsWithoutCase(ParentOf(candidate.relative), ParentOf(chosen.relative)))
                continue;
            if (candidate.size / kVariantSizeRatio > chosen.size || chosen.size / kVariantSizeRatio > candidate.size)
                continue;
            const std::wstring key = NameKey(StemOf(candidate.name));
            size_t shared = 0;
            while (shared < key.size() && shared < chosen_key.size() && key[shared] == chosen_key[shared])
                ++shared;
            if (shared < 4)
                continue;
            found.push_back(&candidate);
        }
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order) - PreferOrdinal orders by path, not address
        std::sort(found.begin(), found.end(), [](const Candidate* left, const Candidate* right) {
            return PreferOrdinal(*left, *right);
        });
        std::vector<const Candidate*> builds;
        for (const Candidate* candidate : found) {
            if (builds.size() >= kMaxExeVariants || limiter.reason() != LimitReason::None)
                break;
            if (is_image(*candidate))
                builds.push_back(candidate);
        }
        if (builds.empty())
            return;
        std::vector<std::wstring> stems{StemOf(chosen.name)};
        for (const Candidate* build : builds)
            stems.push_back(StemOf(build->name));
        const std::vector<std::wstring> labels = BuildLabels(stems);
        choice.label = labels[0];
        for (size_t index = 0; index < builds.size(); ++index) {
            // A variant always has a label: one whose name is what the builds share is named by its whole stem.
            choice.variants.push_back(
                ExeVariant{builds[index]->path, labels[index + 1].empty() ? stems[index + 1] : labels[index + 1]});
        }
    };
    const auto choose = [&](ExeRule rule, const Candidate& candidate) {
        choice.rule = rule;
        choice.path = candidate.path;
        collect_variants(candidate);
        return choice;
    };
    // The launcher's own answer counts only when it is a candidate this walk found, which means it is a real file,
    // inside the folder, within the depth limit and not one of the refused names.
    const Candidate* named = nullptr;
    const std::wstring manifest_name = NormalizeRelative(manifest_exe);
    if (!manifest_name.empty() && !EscapesFolder(manifest_name)) {
        for (const Candidate& candidate : candidates) {
            if (EqualsWithoutCase(candidate.relative, manifest_name))
                named = &candidate;
        }
    }
    std::vector<size_t> shipping;
    for (size_t index = 0; index < candidates.size(); ++index) {
        if (IsShippingName(candidates[index].name))
            shipping.push_back(index);
    }
    // 1. A shipping build: the named one when the launcher names one, else the largest.
    if (named != nullptr && IsShippingName(named->name))
        return choose(ExeRule::ManifestName, *named);
    if (const Candidate* best = Largest(candidates, shipping); best != nullptr)
        return choose(ExeRule::Shipping, *best);

    // Sizes descend and ties go to the ordinal winner.
    std::vector<size_t> by_size(candidates.size());
    for (size_t index = 0; index < by_size.size(); ++index)
        by_size[index] = index;
    std::sort(by_size.begin(), by_size.end(), [&candidates](size_t left, size_t right) {
        if (candidates[left].size != candidates[right].size)
            return candidates[left].size > candidates[right].size;
        return candidates[left].path < candidates[right].path;
    });

    // 2. The launcher's answer, unless it is only the program that starts the game: a store names what it has to run,
    // and that is often a small starter beside the real binary (`PlayGTAV.exe`, 0.5 MB, beside a 53 MB game).
    const Candidate* largest = nullptr;
    for (const size_t index : by_size) {
        if (named != nullptr && candidates[index].size / kStarterSizeRatio <= named->size)
            return choose(ExeRule::ManifestName, *named);
        if (limiter.reason() != LimitReason::None)
            break;
        if (is_image(candidates[index])) {
            largest = &candidates[index];
            break;
        }
    }
    // 3. The program named after the game, the closest name first and the largest of equals: the largest file of an
    // install is often an installer, a tool or an engine's helper.
    const std::wstring game_name = FolderName(install_folder);
    std::vector<std::pair<size_t, size_t>> by_name;  // the length of the match, and the place in `by_size`
    for (size_t place = 0; place < by_size.size(); ++place) {
        if (const size_t match = NameMatch(candidates[by_size[place]].name, game_name); match != 0)
            by_name.emplace_back(match, place);
    }
    std::stable_sort(by_name.begin(), by_name.end(),
                     [](const auto& left, const auto& right) { return left.first > right.first; });
    for (const auto& match : by_name) {
        const Candidate& candidate = candidates[by_size[match.second]];
        if (&candidate == largest || is_image(candidate))
            return choose(ExeRule::GameName, candidate);
    }
    // 4. The largest image.
    if (largest != nullptr)
        return choose(ExeRule::LargestImage, *largest);
    if (named != nullptr)
        return choose(ExeRule::ManifestName, *named);
    choice.reason = limiter.reason() == LimitReason::None ? "no candidate in the install folder carries a PE signature"
                                                         : "the scan stopped before a candidate could be read";
    return choice;
}

}  // namespace ce::frontend::agent
