// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Authentication for the loopback web UI (llm-wiki/webui.md, invariant 5.1/5.2/5.3).
//
// Three secrets per server spin-up, all from BCryptGenRandom in production and from an injected source in
// tests:
//   sessionPrefix  - part of the URL path, so a cookie scoped to /s/<prefix>/ cannot be replayed on another
//                    CE instance (cookies ignore the port, the path is what scopes them);
//   cookieValue    - the session cookie value;
//   csrfToken      - the value a mutating request must echo in X-CE-CSRF.
// Bootstrap links carry a single-use token with a 300 s lifetime; at most four may be pending, one per
// "Open" click. Tokens are compared in constant time and consumed, so a replayed link gets 410.
//
// The random source is a callable so tests never touch the real generator; the production source lives in
// webui_auth_random.cpp and is the only place that includes bcrypt.h.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui {

// Fills `buffer` with cryptographically strong bytes. Returns false on failure; the caller must then refuse
// to start the server rather than fall back to something weaker.
using RandomBytes = std::function<bool(uint8_t* buffer, size_t length)>;

struct WebUiSecrets {
    std::string session_prefix;  // 24 lower-case hex characters (12 bytes)
    std::string cookie_value;    // 64 lower-case hex characters (32 bytes)
    std::string csrf_token;      // 64 lower-case hex characters (32 bytes)
};

constexpr size_t kSessionPrefixBytes = 12;
constexpr size_t kCookieValueBytes = 32;
constexpr size_t kCsrfTokenBytes = 32;
constexpr size_t kBootstrapTokenBytes = 32;
constexpr size_t kMaxPendingBootstrapTokens = 4;
constexpr int64_t kBootstrapTokenTtlMs = 300000;

bool GenerateSecrets(const RandomBytes& random, WebUiSecrets& out);

// Lower-case hex of `bytes`; `HexToBytes` is the inverse and rejects anything that is not exactly that.
std::string ToHex(const uint8_t* bytes, size_t length);
bool FromHex(std::string_view hex, std::vector<uint8_t>& out);

// Comparison whose running time depends only on the longer input's length, never on where it differs.
bool ConstantTimeEquals(std::string_view a, std::string_view b);

// One outstanding bootstrap link. `token` only leaves Issue() and never appears in a log line.
class BootstrapTokens {
public:
    explicit BootstrapTokens(size_t max_pending = kMaxPendingBootstrapTokens, int64_t ttl_ms = kBootstrapTokenTtlMs);

    // Issues a token, dropping the oldest pending one when the table is full. The empty string means the
    // random source failed.
    std::string Issue(const RandomBytes& random, int64_t now_ms);

    enum class ConsumeResult {
        Accepted,
        Unknown,      // never issued, or already consumed
        Expired,      // past its 300 s lifetime; also removed
        NotYetValid,  // `now_ms` before the issue time (clock went backwards)
    };
    ConsumeResult Consume(std::string_view token, int64_t now_ms);

    // True while at least one unexpired, unconsumed token exists: the idle timer stays disarmed.
    bool HasPending(int64_t now_ms) const;
    // The first moment a pending token stops counting as pending (the server's poll sleeps until then at most), or
    // -1 when none is pending.
    int64_t NextExpiryMs() const;
    size_t pending() const;
    // Drops expired entries; call once per poll tick so `pending()` stays truthful.
    void PruneExpired(int64_t now_ms);

private:
    struct Entry {
        std::string token;
        int64_t issued_ms = 0;
    };
    // The sweep both Issue and PruneExpired need; the caller holds mutex_.
    void PruneExpiredLocked(int64_t now_ms);

    size_t max_pending_;
    int64_t ttl_ms_;
    // The tray issues a token on its own thread while the server loop prunes, tests and consumes on its own: the
    // table is the one place both touch, so it carries its own lock rather than assuming a caller order.
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;  // oldest first, guarded by mutex_
};

// Cookie helpers. `ParseCookieValue` accepts the RFC 6265 `a=b; c=d` form and returns the value of `name`.
std::string_view ParseCookieValue(std::string_view cookie_header, std::string_view name);
// `ce_sid=<value>; HttpOnly; SameSite=Strict; Path=/s/<prefix>/`
std::string BuildSessionCookie(std::string_view cookie_name, std::string_view cookie_value,
                               std::string_view session_prefix);

// The bootstrap link the tray opens: http://127.0.0.1:<port>/s/<prefix>/auth?token=<token>
std::string BuildBootstrapUrl(uint16_t port, std::string_view session_prefix, std::string_view token);

// Production random source (BCryptGenRandom). Only this symbol needs the crypto library.
bool SystemRandomBytes(uint8_t* buffer, size_t length);

}  // namespace ce::frontend::webui
