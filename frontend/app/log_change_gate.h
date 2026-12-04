// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Log-on-change with counted repeats for the frontend (llm-wiki/webui.md, invariant 11).
//
// The frontend cannot include common/, so it cannot use ce::log_meter::ChangeGate. This is the same contract
// in the same shape: a value that did not change is counted instead of logged, and the count is reported when
// it changes or when a reporting interval has elapsed. A rejected request every millisecond must produce one
// line per reason, not one per request.

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ce::frontend::webui {

class ChangeGate {
public:
    // Reports a `key` that now has `value`. True means "log this line"; the caller appends
    // SuppressedSummary(key) to say how many equal reports were folded.
    bool Changed(std::string_view key, std::string_view value) {
        auto it = entries_.find(std::string(key));
        if (it == entries_.end()) {
            entries_.emplace(std::string(key), Entry{std::string(value), 0, 0});
            return true;
        }
        if (it->second.value != value) {
            it->second.value.assign(value);
            it->second.repeats = 0;
            return true;
        }
        ++it->second.repeats;
        ++it->second.total;
        return false;
    }

    // How many equal reports were folded since the last Changed() or Take(), and reset the count.
    uint64_t Take(std::string_view key) {
        auto it = entries_.find(std::string(key));
        if (it == entries_.end())
            return 0;
        const uint64_t repeats = it->second.repeats;
        it->second.repeats = 0;
        return repeats;
    }

    uint64_t total(std::string_view key) const {
        auto it = entries_.find(std::string(key));
        return it == entries_.end() ? 0 : it->second.total;
    }

    // " (N more)" for the summary line, or "" when nothing was folded.
    std::string SuppressedSuffix(std::string_view key) {
        const uint64_t repeats = Take(key);
        if (repeats == 0)
            return {};
        return " (" + std::to_string(repeats) + " more)";
    }

    void Reset() { entries_.clear(); }
    size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::string value;
        uint64_t repeats = 0;
        uint64_t total = 0;
    };
    std::unordered_map<std::string, Entry> entries_;
};

}  // namespace ce::frontend::webui
