// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_auth.h"

#include <algorithm>
#include <cstdio>

namespace ce::frontend::webui {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

// The byte a hex digit stands for, or -1. Accepts both cases, because a URL a person retyped may differ.
int HexNibble(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool FillRandom(const RandomBytes& random, uint8_t* buffer, size_t length) {
    return random && random(buffer, length);
}

}  // namespace

std::string ToHex(const uint8_t* bytes, size_t length) {
    std::string hex;
    if (!bytes)
        return hex;
    hex.resize(length * 2);
    for (size_t index = 0; index < length; ++index) {
        hex[index * 2] = kHexDigits[bytes[index] >> 4];
        hex[index * 2 + 1] = kHexDigits[bytes[index] & 0x0F];
    }
    return hex;
}

bool FromHex(std::string_view hex, std::vector<uint8_t>& out) {
    out.clear();
    if (hex.empty() || (hex.size() % 2) != 0)
        return false;
    out.reserve(hex.size() / 2);
    for (size_t index = 0; index < hex.size(); index += 2) {
        const int high = HexNibble(hex[index]);
        const int low = HexNibble(hex[index + 1]);
        if (high < 0 || low < 0) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return true;
}

bool ConstantTimeEquals(std::string_view a, std::string_view b) {
    // The length itself is not a secret (the formats are fixed), but the loop must not stop early on a
    // differing byte, and it runs over the longer input so an early mismatch is not faster.
    const size_t longest = (std::max)(a.size(), b.size());
    unsigned diff = static_cast<unsigned>(a.size() ^ b.size());
    for (size_t index = 0; index < longest; ++index) {
        const unsigned char left = index < a.size() ? static_cast<unsigned char>(a[index]) : 0;
        const unsigned char right = index < b.size() ? static_cast<unsigned char>(b[index]) : 0;
        diff |= static_cast<unsigned>(left ^ right);
    }
    return diff == 0;
}

bool GenerateSecrets(const RandomBytes& random, WebUiSecrets& out) {
    uint8_t buffer[kSessionPrefixBytes + kCookieValueBytes + kCsrfTokenBytes] = {};
    if (!FillRandom(random, buffer, sizeof(buffer)))
        return false;
    out.session_prefix = ToHex(buffer, kSessionPrefixBytes);
    out.cookie_value = ToHex(buffer + kSessionPrefixBytes, kCookieValueBytes);
    out.csrf_token = ToHex(buffer + kSessionPrefixBytes + kCookieValueBytes, kCsrfTokenBytes);
    std::fill(std::begin(buffer), std::end(buffer), uint8_t{0});
    return out.session_prefix.size() == kSessionPrefixBytes * 2 && out.cookie_value.size() == kCookieValueBytes * 2 &&
           out.csrf_token.size() == kCsrfTokenBytes * 2;
}

BootstrapTokens::BootstrapTokens(size_t max_pending, int64_t ttl_ms)
    : max_pending_(max_pending == 0 ? 1 : max_pending), ttl_ms_(ttl_ms <= 0 ? kBootstrapTokenTtlMs : ttl_ms) {}

std::string BootstrapTokens::Issue(const RandomBytes& random, int64_t now_ms) {
    uint8_t bytes[kBootstrapTokenBytes] = {};
    if (!FillRandom(random, bytes, sizeof(bytes)))
        return {};
    const std::string token = ToHex(bytes, sizeof(bytes));
    std::fill(std::begin(bytes), std::end(bytes), uint8_t{0});
    std::lock_guard<std::mutex> lock(mutex_);
    PruneExpiredLocked(now_ms);
    while (entries_.size() >= max_pending_)
        entries_.erase(entries_.begin());
    entries_.push_back(Entry{token, now_ms});
    return token;
}

BootstrapTokens::ConsumeResult BootstrapTokens::Consume(std::string_view token, int64_t now_ms) {
    if (token.empty())
        return ConsumeResult::Unknown;
    // No prune first: an expired token must answer Expired (the page says "this link has expired"), which is more
    // useful than the Unknown a prune would leave behind. PruneExpiredLocked belongs to the poll tick.
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (!ConstantTimeEquals(it->token, token))
            continue;
        const int64_t age = now_ms - it->issued_ms;
        entries_.erase(it);
        if (age < 0)
            return ConsumeResult::NotYetValid;
        if (age > ttl_ms_)
            return ConsumeResult::Expired;
        return ConsumeResult::Accepted;
    }
    return ConsumeResult::Unknown;
}

bool BootstrapTokens::HasPending(int64_t now_ms) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Entry& entry : entries_) {
        const int64_t age = now_ms - entry.issued_ms;
        if (age >= 0 && age <= ttl_ms_)
            return true;
    }
    return false;
}

int64_t BootstrapTokens::NextExpiryMs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    int64_t earliest = -1;
    for (const Entry& entry : entries_) {
        // HasPending counts a token up to and including `issued + ttl`; one millisecond later it is gone.
        const int64_t expiry = entry.issued_ms + ttl_ms_ + 1;
        if (earliest < 0 || expiry < earliest)
            earliest = expiry;
    }
    return earliest;
}

size_t BootstrapTokens::pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

void BootstrapTokens::PruneExpired(int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    PruneExpiredLocked(now_ms);
}

// The caller already holds mutex_: Issue and PruneExpired both need the same sweep.
void BootstrapTokens::PruneExpiredLocked(int64_t now_ms) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&](const Entry& entry) {
                                      const int64_t age = now_ms - entry.issued_ms;
                                      // A token whose clock stamp lies in the future is not expired: the
                                      // wall clock moved, and Consume reports NotYetValid for it.
                                      return age > ttl_ms_;
                                  }),
                   entries_.end());
}

std::string_view ParseCookieValue(std::string_view cookie_header, std::string_view name) {
    size_t offset = 0;
    while (offset < cookie_header.size()) {
        size_t end = cookie_header.find(';', offset);
        if (end == std::string_view::npos)
            end = cookie_header.size();
        std::string_view pair = cookie_header.substr(offset, end - offset);
        while (!pair.empty() && (pair.front() == ' ' || pair.front() == '\t'))
            pair.remove_prefix(1);
        while (!pair.empty() && (pair.back() == ' ' || pair.back() == '\t'))
            pair.remove_suffix(1);
        const size_t equals = pair.find('=');
        if (equals != std::string_view::npos) {
            std::string_view key = pair.substr(0, equals);
            while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
                key.remove_suffix(1);
            if (key == name) {
                std::string_view value = pair.substr(equals + 1);
                // A quoted value is legal in RFC 6265 and browsers never send one for a value this server
                // set, so it is accepted but the quotes are not part of the token.
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                    value = value.substr(1, value.size() - 2);
                return value;
            }
        }
        offset = end + 1;
    }
    return {};
}

std::string BuildSessionCookie(std::string_view cookie_name, std::string_view cookie_value,
                               std::string_view session_prefix) {
    std::string cookie;
    cookie.reserve(cookie_name.size() + cookie_value.size() + session_prefix.size() + 64);
    cookie.append(cookie_name);
    cookie.push_back('=');
    cookie.append(cookie_value);
    cookie.append("; HttpOnly; SameSite=Strict; Path=/s/");
    cookie.append(session_prefix);
    cookie.push_back('/');
    return cookie;
}

std::string BuildBootstrapUrl(uint16_t port, std::string_view session_prefix, std::string_view token) {
    std::string url = "http://127.0.0.1:";
    url.append(std::to_string(port));
    url.append("/s/");
    url.append(session_prefix);
    url.append("/auth?token=");
    url.append(token);
    return url;
}

}  // namespace ce::frontend::webui
