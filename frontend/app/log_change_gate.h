// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Log-on-change with counted repeats for the frontend (llm-wiki/webui-plan.md section 11).
//
// The frontend cannot include common/, so it cannot use ce::log_meter::ChangeGate. This keeps that contract for
// lines keyed by name: the first report of a key is logged, so is a report whose value differs from the key's last
// one, and an equal report is folded - unless a heartbeat is set and that long has passed since the key's last
// logged line. Every logged line learns how many equal reports were folded since the key's previous line, so the
// suppression loses no count, and TakeSuppressed() hands what is left to a closing summary. A rejected request
// every millisecond produces one line per reason and heartbeat, not one per request.
//
// Not thread-safe: one owner thread, as every frontend log site that uses it.

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace ce::frontend {

class ChangeGate {
public:
    struct Verdict {
        bool log = false;
        uint64_t suppressed = 0;  // equal reports folded since this key's previous logged line
        explicit operator bool() const { return log; }
    };

    ChangeGate() = default;
    // `heartbeat_ms` > 0 logs an unchanged key again once that long has passed since its last logged line.
    explicit ChangeGate(int64_t heartbeat_ms) : heartbeat_ms_(heartbeat_ms) {}

    // `now_ms` only matters with a heartbeat; any monotonic millisecond clock works.
    Verdict Observe(std::string_view key, std::string_view value, int64_t now_ms = 0) {
        auto it = entries_.find(key);
        if (it == entries_.end()) {
            entries_.emplace(std::string(key), Entry{std::string(value), now_ms, 0});
            return {true, 0};
        }
        Entry& entry = it->second;
        const bool heartbeat = heartbeat_ms_ > 0 && now_ms - entry.last_log_ms >= heartbeat_ms_;
        if (entry.value == value && !heartbeat) {
            ++entry.suppressed;
            return {};
        }
        entry.value.assign(value);
        entry.last_log_ms = now_ms;
        const uint64_t suppressed = entry.suppressed;
        entry.suppressed = 0;
        return {true, suppressed};
    }

    // The folded reports no logged line has carried yet, for a closing summary; they are reported only once.
    uint64_t TakeSuppressed(std::string_view key) {
        auto it = entries_.find(key);
        if (it == entries_.end())
            return 0;
        const uint64_t suppressed = it->second.suppressed;
        it->second.suppressed = 0;
        return suppressed;
    }

    // Calls `visit(key, suppressed)` for every key with folded reports, and clears them.
    void TakeAllSuppressed(const std::function<void(const std::string&, uint64_t)>& visit) {
        for (auto& entry : entries_) {
            if (entry.second.suppressed == 0)
                continue;
            const uint64_t suppressed = entry.second.suppressed;
            entry.second.suppressed = 0;
            visit(entry.first, suppressed);
        }
    }

    void Reset() { entries_.clear(); }

private:
    struct Entry {
        std::string value;
        int64_t last_log_ms = 0;
        uint64_t suppressed = 0;
    };
    std::map<std::string, Entry, std::less<>> entries_;
    int64_t heartbeat_ms_ = 0;
};

// " (+N unchanged)" when a gate folded repeats, "" otherwise.
inline std::string SuppressedNote(uint64_t suppressed) {
    if (suppressed == 0)
        return {};
    return " (+" + std::to_string(suppressed) + " unchanged)";
}

}  // namespace ce::frontend
