// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_http.h"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

// The statuses a rejection can carry (invariant 5.3). The parser decides the answer, so a route never has to
// translate an error code into a status itself.
constexpr int kStatusBadRequest = 400;
constexpr int kStatusMethodNotAllowed = 405;
constexpr int kStatusLengthRequired = 411;
constexpr int kStatusContentTooLarge = 413;
constexpr int kStatusUriTooLong = 414;
constexpr int kStatusHeadersTooLarge = 431;
constexpr int kStatusNotImplemented = 501;
constexpr int kStatusVersionNotSupported = 505;

constexpr char kSpace = ' ';
constexpr char kTab = '\t';

// C0 controls and DEL: never allowed in a request line, a header value (TAB excepted) or a decoded target.
bool IsControl(char character) {
    const int value = static_cast<unsigned char>(character);
    return value < 0x20 || value == 0x7F;
}

// RFC 9110 tchar, minus ALPHA and DIGIT which the caller checks first.
constexpr std::string_view kTokenPunctuation = "!#$%&'*+-.^_`|~";

bool IsTokenChar(char character) {
    const int value = static_cast<unsigned char>(character);
    if ((value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z')) {
        return true;
    }
    return kTokenPunctuation.find(character) != std::string_view::npos;
}

char ToLowerAscii(char character) {
    if (character >= 'A' && character <= 'Z') {
        return static_cast<char>(character - 'A' + 'a');
    }
    return character;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

// Header field values carry optional leading and trailing SP/TAB; everything between them is significant.
std::string_view TrimOptionalWhitespace(std::string_view text) {
    size_t begin = 0;
    while (begin < text.size() && (text[begin] == kSpace || text[begin] == kTab)) {
        ++begin;
    }
    size_t end = text.size();
    while (end > begin && (text[end - 1] == kSpace || text[end - 1] == kTab)) {
        --end;
    }
    return text.substr(begin, end - begin);
}

int HexValue(char character) {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

// A '%' that is not followed by two hex digits. The query is not decoded here, so its escapes are checked without
// building a string.
bool HasBadPercentEscape(std::string_view text) {
    for (size_t index = 0; index < text.size(); ++index) {
        if (text[index] != '%')
            continue;
        if (index + 2 >= text.size())
            return true;
        if (HexValue(text[index + 1]) < 0 || HexValue(text[index + 2]) < 0)
            return true;
        index += 2;
    }
    return false;
}

// "%00": a NUL is never a legitimate part of a target, and the decoder would otherwise hand one to a route.
bool HasEncodedNul(std::string_view text) {
    for (size_t index = 0; index + 2 < text.size(); ++index) {
        if (text[index] == '%' && text[index + 1] == '0' && text[index + 2] == '0')
            return true;
    }
    return false;
}

bool HasControl(std::string_view text) {
    for (const char character : text) {
        if (IsControl(character)) {
            return true;
        }
    }
    return false;
}

enum class LineStatus { Found, NeedMore, TooLong, LoneCarriageReturn };

struct LineScan {
    LineStatus status = LineStatus::NeedMore;
    std::string_view content;  // Found: the line without its terminator. NeedMore: the bytes known so far.
    size_t terminator = 0;     // Found: 1 for a bare LF, 2 for CRLF
};

// Locates one CRLF- or LF-terminated line. `max_content` bounds the line without its terminator, and a line
// that can no longer fit is refused before its terminator arrives, so a slow client cannot grow the buffer
// past the limit. A CR is only ever allowed directly before the LF that ends the line.
LineScan ScanLine(std::string_view buffer, size_t max_content) {
    LineScan scan;
    const size_t newline = buffer.find('\n');
    if (newline == std::string_view::npos) {
        for (size_t index = 0; index < buffer.size(); ++index) {
            if (buffer[index] == '\r' && index + 1 < buffer.size()) {
                scan.status = LineStatus::LoneCarriageReturn;
                return scan;
            }
        }
        // A trailing CR may still become the CRLF terminator, so it does not count towards the line.
        const size_t pending = !buffer.empty() && buffer.back() == '\r' ? buffer.size() - 1 : buffer.size();
        scan.content = buffer.substr(0, pending);
        scan.status = pending > max_content ? LineStatus::TooLong : LineStatus::NeedMore;
        return scan;
    }
    const size_t trailing = newline > 0 && buffer[newline - 1] == '\r' ? 1 : 0;
    scan.content = buffer.substr(0, newline - trailing);
    scan.terminator = 1 + trailing;
    if (scan.content.size() > max_content) {
        scan.status = LineStatus::TooLong;
        return scan;
    }
    if (scan.content.find('\r') != std::string_view::npos) {
        scan.status = LineStatus::LoneCarriageReturn;
        return scan;
    }
    scan.status = LineStatus::Found;
    return scan;
}

bool IsSupportedMethod(std::string_view method) {
    return method == "GET" || method == "HEAD" || method == "POST" || method == "PUT" || method == "DELETE" ||
           method == "OPTIONS";
}

// Digits only: no sign, no blanks, no prefixes, no overflow.
bool ParseDecimalSize(std::string_view text, size_t& out) {
    if (text.empty()) {
        return false;
    }
    constexpr size_t kMaxValue = std::numeric_limits<size_t>::max();
    size_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        const size_t digit = static_cast<size_t>(character - '0');
        if (value > (kMaxValue - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

struct ConnectionPreferences {
    bool close = false;
    bool keep_alive = false;
};

// A comma-separated hop-by-hop token list. Uninteresting tokens ("te", "upgrade") are ignored on purpose:
// only persistence matters to a single-request-per-connection server.
ConnectionPreferences ParseConnectionPreferences(std::string_view value) {
    ConnectionPreferences preferences;
    size_t position = 0;
    while (position < value.size()) {
        const size_t comma = value.find(',', position);
        const size_t stop = comma == std::string_view::npos ? value.size() : comma;
        const std::string_view token = TrimOptionalWhitespace(value.substr(position, stop - position));
        if (EqualsIgnoreCase(token, "close")) {
            preferences.close = true;
        } else if (EqualsIgnoreCase(token, "keep-alive")) {
            preferences.keep_alive = true;
        }
        position = stop + 1;
    }
    return preferences;
}

HttpParseOutcome NeedMoreOutcome() {
    return HttpParseOutcome{HttpParseState::NeedMore, HttpParseError::None, 0, 0};
}

HttpParseOutcome RejectedOutcome(HttpParseError error, int status, size_t buffer_bytes) {
    // The caller closes the connection after answering, so the whole buffered tail may be dropped.
    return HttpParseOutcome{HttpParseState::Rejected, error, buffer_bytes, status};
}

}  // namespace

HttpParseOutcome ParseHttpRequest(std::string_view buffer, const HttpLimits& limits, HttpRequest& out) {
    const size_t available = buffer.size();

    // ---- request line -----------------------------------------------------------------------------
    const LineScan request_line = ScanLine(buffer, limits.request_line_bytes);
    if (request_line.status == LineStatus::NeedMore) {
        return NeedMoreOutcome();
    }
    if (request_line.status == LineStatus::TooLong) {
        return RejectedOutcome(HttpParseError::RequestLineTooLong, kStatusUriTooLong, available);
    }
    if (request_line.status == LineStatus::LoneCarriageReturn) {
        return RejectedOutcome(HttpParseError::RequestLineMalformed, kStatusBadRequest, available);
    }

    const std::string_view line = request_line.content;
    const size_t first_space = line.find(kSpace);
    size_t second_space = std::string_view::npos;
    if (first_space != std::string_view::npos) {
        second_space = line.find(kSpace, first_space + 1);
    }
    // Exactly three non-empty tokens: no double space, no missing version, no trailing space.
    if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
        line.find(kSpace, second_space + 1) != std::string_view::npos) {
        return RejectedOutcome(HttpParseError::RequestLineMalformed, kStatusBadRequest, available);
    }
    if (HasControl(line)) {
        return RejectedOutcome(HttpParseError::RequestLineMalformed, kStatusBadRequest, available);
    }
    const std::string_view method = line.substr(0, first_space);
    const std::string_view target = line.substr(first_space + 1, second_space - first_space - 1);
    const std::string_view version = line.substr(second_space + 1);
    if (method.empty() || target.empty() || version.empty()) {
        return RejectedOutcome(HttpParseError::RequestLineMalformed, kStatusBadRequest, available);
    }
    if (!IsSupportedMethod(method)) {
        return RejectedOutcome(HttpParseError::MethodInvalid, kStatusMethodNotAllowed, available);
    }
    if (target.size() > limits.target_bytes) {
        return RejectedOutcome(HttpParseError::TargetTooLong, kStatusUriTooLong, available);
    }
    // Origin-form only: `*` and absolute-form ("http://host/path") are refused rather than repaired.
    if (target.front() != '/') {
        return RejectedOutcome(HttpParseError::TargetInvalid, kStatusBadRequest, available);
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return RejectedOutcome(HttpParseError::VersionUnsupported, kStatusVersionNotSupported, available);
    }

    // ---- header fields ----------------------------------------------------------------------------
    std::vector<HttpHeader> headers;
    size_t position = line.size() + request_line.terminator;
    size_t header_wire_bytes = 0;
    size_t header_lines = 0;
    size_t header_end = 0;
    for (;;) {
        const LineScan scan = ScanLine(buffer.substr(position), limits.header_bytes);
        if (scan.status == LineStatus::LoneCarriageReturn) {
            return RejectedOutcome(HttpParseError::HeaderMalformed, kStatusBadRequest, available);
        }
        if (scan.status == LineStatus::TooLong) {
            return RejectedOutcome(HttpParseError::HeaderTooLarge, kStatusHeadersTooLarge, available);
        }
        if (scan.status == LineStatus::NeedMore) {
            // The pending line needs at least its LF; past that the block can never fit.
            if (header_wire_bytes + scan.content.size() + 1 > limits.header_bytes) {
                return RejectedOutcome(HttpParseError::HeaderTooLarge, kStatusHeadersTooLarge, available);
            }
            return NeedMoreOutcome();
        }
        const size_t wire = scan.content.size() + scan.terminator;
        position += wire;
        if (scan.content.empty()) {
            header_end = position;  // the blank line itself is not a header line and not counted
            break;
        }
        if (header_wire_bytes + wire > limits.header_bytes) {
            return RejectedOutcome(HttpParseError::HeaderTooLarge, kStatusHeadersTooLarge, available);
        }
        header_wire_bytes += wire;
        if (header_lines + 1 > limits.header_lines) {
            return RejectedOutcome(HttpParseError::TooManyHeaders, kStatusHeadersTooLarge, available);
        }
        ++header_lines;
        // obs-fold (RFC 9110 5.2): a continuation line is refused, not unfolded.
        if (scan.content.front() == kSpace || scan.content.front() == kTab) {
            return RejectedOutcome(HttpParseError::HeaderMalformed, kStatusBadRequest, available);
        }
        const size_t colon = scan.content.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            return RejectedOutcome(HttpParseError::HeaderMalformed, kStatusBadRequest, available);
        }
        const std::string_view name = scan.content.substr(0, colon);
        for (const char character : name) {
            if (!IsTokenChar(character)) {  // also covers whitespace before the colon
                return RejectedOutcome(HttpParseError::HeaderMalformed, kStatusBadRequest, available);
            }
        }
        const std::string_view value = TrimOptionalWhitespace(scan.content.substr(colon + 1));
        for (const char character : value) {
            if (IsControl(character) && character != kTab) {
                return RejectedOutcome(HttpParseError::HeaderMalformed, kStatusBadRequest, available);
            }
        }
        headers.push_back(HttpHeader{std::string(name), std::string(value)});
    }

    // ---- target -> path and query -----------------------------------------------------------------
    HttpRequest request;
    request.method.assign(method);
    request.target.assign(target);
    request.version.assign(version);
    request.headers = std::move(headers);

    // A fragment starts at '#' and runs to the end, so a '?' behind it is not a query separator.
    const size_t fragment = target.find('#');
    const std::string_view without_fragment = target.substr(0, fragment);  // npos keeps the whole target
    const size_t question = without_fragment.find('?');
    std::string_view raw_path = without_fragment;
    std::string_view raw_query;
    if (question != std::string_view::npos) {
        raw_path = without_fragment.substr(0, question);
        raw_query = without_fragment.substr(question + 1);
    }
    if (!PercentDecode(raw_path, request.path)) {
        return RejectedOutcome(HttpParseError::BadPercentEscape, kStatusBadRequest, available);
    }
    // The query is kept raw: ParseQuery splits it on '&' first and decodes each pair once, because decoding the
    // whole query here would turn an escaped '&' or '+' inside a value into a separator or a space. Its escapes are
    // still validated here, since a malformed target is a malformed request wherever the '%' sits.
    if (HasBadPercentEscape(raw_query) || HasEncodedNul(raw_query)) {
        return RejectedOutcome(HttpParseError::BadPercentEscape, kStatusBadRequest, available);
    }
    request.query.assign(raw_query);
    // A decoded control character (NUL included) is never a real path byte, and a raw one is never a real query
    // byte; either would poison a log line. ParseQuery drops a pair that decodes to a control character.
    if (HasControl(request.path) || HasControl(request.query)) {
        return RejectedOutcome(HttpParseError::TargetInvalid, kStatusBadRequest, available);
    }

    // ---- message framing --------------------------------------------------------------------------
    bool has_transfer_encoding = false;
    for (const HttpHeader& header : request.headers) {
        if (EqualsIgnoreCase(header.name, "transfer-encoding")) {
            has_transfer_encoding = true;
        }
    }
    if (has_transfer_encoding) {
        return RejectedOutcome(HttpParseError::TransferEncodingUnsupported, kStatusNotImplemented, available);
    }

    bool has_content_length = false;
    size_t declared_length = 0;
    bool connection_close = false;
    bool connection_keep_alive = false;
    for (const HttpHeader& header : request.headers) {
        if (EqualsIgnoreCase(header.name, "content-length")) {
            // More than one, agreeing or not, is refused: the framing must be unambiguous.
            if (has_content_length || !ParseDecimalSize(header.value, declared_length)) {
                return RejectedOutcome(HttpParseError::ContentLengthInvalid, kStatusBadRequest, available);
            }
            has_content_length = true;
        } else if (EqualsIgnoreCase(header.name, "connection")) {
            // Duplicates are a union, not a replacement: a request that asks to close and to keep alive both
            // asks to close (RFC 9110 7.6.1), and taking the last value would report the wrong persistence.
            const ConnectionPreferences preferences = ParseConnectionPreferences(header.value);
            connection_close = connection_close || preferences.close;
            connection_keep_alive = connection_keep_alive || preferences.keep_alive;
        }
    }
    const bool body_expected = request.method == "POST" || request.method == "PUT";
    if (!has_content_length && body_expected) {
        return RejectedOutcome(HttpParseError::ContentLengthInvalid, kStatusLengthRequired, available);
    }
    const bool large = !limits.large_body_path.empty() && request.path == limits.large_body_path;
    if (declared_length > (large ? std::max(limits.body_bytes, limits.large_body_bytes) : limits.body_bytes)) {
        return RejectedOutcome(HttpParseError::BodyTooLarge, kStatusContentTooLarge, available);
    }
    if (declared_length > available - header_end) {
        return NeedMoreOutcome();
    }

    request.keep_alive = request.version == "HTTP/1.1";
    if (connection_close) {
        request.keep_alive = false;
    } else if (connection_keep_alive) {
        request.keep_alive = true;
    }
    if (declared_length > 0) {
        request.body.assign(buffer.substr(header_end, declared_length));
    }

    out = std::move(request);
    return HttpParseOutcome{HttpParseState::Complete, HttpParseError::None, header_end + declared_length, 0};
}

std::string_view HttpRequest::Header(std::string_view name) const {
    for (const HttpHeader& header : headers) {
        if (EqualsIgnoreCase(header.name, name)) {
            return header.value;
        }
    }
    return {};
}

std::vector<std::string_view> HttpRequest::Headers(std::string_view name) const {
    std::vector<std::string_view> matches;
    for (const HttpHeader& header : headers) {
        if (EqualsIgnoreCase(header.name, name)) {
            matches.push_back(header.value);
        }
    }
    return matches;
}

bool PercentDecode(std::string_view text, std::string& out, bool plus_is_space) {
    std::string decoded;
    decoded.reserve(text.size());
    for (size_t index = 0; index < text.size(); ++index) {
        const char character = text[index];
        if (character == '%') {
            if (index + 2 >= text.size()) {
                return false;
            }
            const int high = HexValue(text[index + 1]);
            const int low = HexValue(text[index + 2]);
            if (high < 0 || low < 0) {
                return false;
            }
            decoded.push_back(static_cast<char>((high << 4) | low));
            index += 2;
            continue;
        }
        if (plus_is_space && character == '+') {
            decoded.push_back(kSpace);
            continue;
        }
        decoded.push_back(character);
    }
    out = std::move(decoded);
    return true;
}

std::string PercentEncodePath(std::string_view text) {
    constexpr char kHexDigits[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(text.size());
    for (const char character : text) {
        const int value = static_cast<unsigned char>(character);
        const bool unreserved = (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
                                (value >= 'a' && value <= 'z') || character == '-' || character == '.' ||
                                character == '_' || character == '~';
        if (unreserved) {
            encoded.push_back(character);
            continue;
        }
        const int high = (value >> 4) & 0x0F;
        const int low = value & 0x0F;
        encoded.push_back('%');
        encoded.push_back(kHexDigits[high]);
        encoded.push_back(kHexDigits[low]);
    }
    return encoded;
}

std::vector<std::pair<std::string, std::string>> ParseQuery(std::string_view query) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (!query.empty() && query.front() == '?') {
        query.remove_prefix(1);
    }
    size_t position = 0;
    while (position < query.size()) {
        const size_t ampersand = query.find('&', position);
        const size_t stop = ampersand == std::string_view::npos ? query.size() : ampersand;
        const std::string_view piece = query.substr(position, stop - position);
        position = stop + 1;
        if (piece.empty()) {
            continue;
        }
        const size_t equals = piece.find('=');
        const std::string_view raw_key = piece.substr(0, equals);  // npos keeps the whole piece
        std::string_view raw_value;
        if (equals != std::string_view::npos) {
            raw_value = piece.substr(equals + 1);
        }
        std::string key;
        std::string value;
        // A pair this side cannot decode is dropped instead of being guessed at, and so is one that decodes to a
        // control byte: the parser only rejected the raw ones.
        if (!PercentDecode(raw_key, key, true) || !PercentDecode(raw_value, value, true)) {
            continue;
        }
        if (HasControl(key) || HasControl(value)) {
            continue;
        }
        bool duplicate = false;
        for (const auto& existing : pairs) {
            if (existing.first == key) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            pairs.emplace_back(std::move(key), std::move(value));
        }
    }
    return pairs;
}

}  // namespace ce::frontend::webui
