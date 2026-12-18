#pragma once

// What the `device` text of an audio source means. Four spellings: nothing follows the Windows default device;
// "communications" follows the one Windows uses for calls; an endpoint id names one device for good; anything else is the
// name Windows shows for it.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ce::audio_device {

inline constexpr std::string_view kCommunications = "communications";

inline char FoldAscii(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

inline bool EqualsIgnoringCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (FoldAscii(left[i]) != FoldAscii(right[i]))
            return false;
    }
    return true;
}

enum class Selector {
    Default,         // follows the Windows default device
    Communications,  // follows the Windows default communications device
    Device,          // one device, by id or name
};

inline Selector ClassifySelector(std::string_view device) {
    if (device.empty())
        return Selector::Default;
    return EqualsIgnoringCase(device, kCommunications) ? Selector::Communications : Selector::Device;
}

// Windows numbers a device it meets again on another port: "Microphone (USB Mic)" becomes "Microphone (2- USB Mic)". The
// name without that number.
inline std::string WithoutPortNumber(std::string_view name) {
    const size_t open = name.find('(');
    if (open == std::string_view::npos)
        return std::string(name);
    size_t at = open + 1;
    while (at < name.size() && name[at] >= '0' && name[at] <= '9')
        ++at;
    if (at == open + 1 || name.substr(at, 2) != "- ")
        return std::string(name);
    return std::string(name.substr(0, open + 1)) + std::string(name.substr(at + 2));
}

struct NameMatch {
    size_t index = 0;
    size_t sameName = 1;      // how many devices carry that name; more than one is settled by the list's order
    bool renumbered = false;  // found under another port number than the one asked for
};

// The device a name means among the ones present: the one called exactly that, or else the only one that is the same but
// for its port number. Several that differ only there are left alone, because nothing says which one was meant.
inline std::optional<NameMatch> MatchName(const std::vector<std::string>& names, std::string_view wanted) {
    std::optional<NameMatch> exact;
    for (size_t i = 0; i < names.size(); ++i) {
        if (!EqualsIgnoringCase(names[i], wanted))
            continue;
        if (exact)
            ++exact->sameName;
        else
            exact = NameMatch{i, 1, false};
    }
    if (exact)
        return exact;
    const std::string bare = WithoutPortNumber(wanted);
    std::optional<NameMatch> renumbered;
    for (size_t i = 0; i < names.size(); ++i) {
        if (!EqualsIgnoringCase(WithoutPortNumber(names[i]), bare))
            continue;
        if (renumbered)
            return std::nullopt;
        renumbered = NameMatch{i, 1, true};
    }
    return renumbered;
}

}  // namespace ce::audio_device
