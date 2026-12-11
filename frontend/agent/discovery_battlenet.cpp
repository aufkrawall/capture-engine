// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_battlenet.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/webui/webui_json.h"

namespace ce::frontend::agent {
namespace {

using ce::frontend::webui::IsValidUtf8;

// The wire types of the format. Groups (3 and 4) are the deprecated nesting and are refused instead of skipped; 6 and
// 7 do not exist.
enum class WireType : uint8_t {
    Varint = 0,
    Fixed64 = 1,
    LengthDelimited = 2,
    Fixed32 = 5,
};

// One field of one message. `data` holds the payload of a length-delimited field, or the four or eight raw bytes of a
// fixed field, which is all this unit ever looks at.
struct Field {
    uint32_t number = 0;
    WireType wire_type = WireType::Varint;
    uint64_t varint = 0;
    std::string data;
};

// A reader over exactly one message's bytes. Nesting is expressed by constructing a second reader over a payload, so
// no call ever descends without the caller saying so and the position of the outer message cannot be disturbed.
class WireReader {
public:
    explicit WireReader(std::string_view bytes) : bytes_(bytes) {}

    ManifestOutcome Parse(std::vector<Field>& out, size_t depth) {
        if (depth > kMaxManifestDepth) {
            return ManifestOutcome{ManifestStatus::LimitExceeded, pos_};
        }
        while (!at_end()) {
            uint64_t tag = 0;
            if (!ReadVarint(tag)) {
                return Outcome();
            }
            const uint64_t number = tag >> 3;
            if (number == 0 || number > 0x1FFFFFFFull) {
                return Fail(ManifestStatus::Malformed);  // field 0 does not exist and the number has 29 bits
            }
            Field field;
            field.number = static_cast<uint32_t>(number);
            switch (static_cast<uint32_t>(tag & 0x7ull)) {
                case 0: {
                    field.wire_type = WireType::Varint;
                    if (!ReadVarint(field.varint)) {
                        return Outcome();
                    }
                    break;
                }
                case 1: {
                    field.wire_type = WireType::Fixed64;
                    if (!ReadFixed(8, field.data)) {
                        return Outcome();
                    }
                    break;
                }
                case 2: {
                    field.wire_type = WireType::LengthDelimited;
                    uint64_t length = 0;
                    if (!ReadVarint(length)) {
                        return Outcome();
                    }
                    // The comparison comes before the copy: a declared length larger than the bytes that are still
                    // there is a malformed document, not an allocation request.
                    if (length > bytes_.size() - pos_) {
                        return Fail(ManifestStatus::Malformed);
                    }
                    const size_t payload = static_cast<size_t>(length);
                    field.data.assign(bytes_.data() + pos_, payload);
                    pos_ += payload;
                    break;
                }
                case 5: {
                    field.wire_type = WireType::Fixed32;
                    if (!ReadFixed(4, field.data)) {
                        return Outcome();
                    }
                    break;
                }
                case 3:
                case 4:
                    // A group needs a matching end tag and a stack this reader deliberately does not have.
                    return Fail(ManifestStatus::Malformed);
                default:
                    return Fail(ManifestStatus::Malformed);  // wire types 6 and 7 are not part of the format
            }
            if (++fields_ > kMaxManifestEntries) {
                return Fail(ManifestStatus::LimitExceeded);
            }
            out.push_back(std::move(field));
        }
        return ManifestOutcome{ManifestStatus::Ok, pos_};
    }

private:
    ManifestOutcome Outcome() const { return ManifestOutcome{status_, error_offset_}; }

    ManifestOutcome Fail(ManifestStatus status) {
        if (status_ == ManifestStatus::Ok) {
            status_ = status;
            error_offset_ = pos_;
        }
        return Outcome();
    }

    bool at_end() const { return pos_ >= bytes_.size(); }

    // At most ten bytes, and the tenth may only carry the single remaining bit: anything longer does not fit a 64-bit
    // value and is refused rather than truncated into a different number.
    bool ReadVarint(uint64_t& out) {
        uint64_t value = 0;
        for (size_t index = 0; index < 10; ++index) {
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // the value was cut off by the end of the message
                return false;
            }
            const unsigned char byte = static_cast<unsigned char>(bytes_[pos_++]);
            if (index == 9 && byte > 1) {
                Fail(ManifestStatus::Malformed);
                return false;
            }
            value |= static_cast<uint64_t>(byte & 0x7Fu) << (index * 7);
            if ((byte & 0x80u) == 0) {
                out = value;
                return true;
            }
        }
        Fail(ManifestStatus::Malformed);
        return false;
    }

    bool ReadFixed(size_t count, std::string& out) {
        if (bytes_.size() - pos_ < count) {
            Fail(ManifestStatus::Malformed);  // the fixed field runs past the end of the message
            return false;
        }
        out.assign(bytes_.data() + pos_, count);
        pos_ += count;
        return true;
    }

    std::string_view bytes_;
    size_t pos_ = 0;
    size_t fields_ = 0;
    ManifestStatus status_ = ManifestStatus::Ok;
    size_t error_offset_ = 0;
};

// The first length-delimited field with that number, or NULL. A later duplicate of a name is not a second value.
const Field* FindStringField(const std::vector<Field>& fields, uint32_t number) {
    for (const Field& field : fields) {
        if (field.number == number && field.wire_type == WireType::LengthDelimited) {
            return &field;
        }
    }
    return nullptr;
}

// A product token the store could have written: printable ASCII, short, and free of the separators that would make it
// a path. This is the first of the two plausibility checks that keep a random binary from being read as a product.
bool IsProductCode(std::string_view text) {
    if (text.empty() || text.size() > 64) {
        return false;
    }
    for (const char character : text) {
        const unsigned char value = static_cast<unsigned char>(character);
        if (value <= 0x20 || value >= 0x7F) {
            return false;
        }
    }
    return true;
}

// An absolute Windows directory the store could have written: a drive letter, a colon and a separator, then any text.
// Control bytes and invalid UTF-8 are refused because the agent turns this string into a path and a log line.
bool LooksLikeWindowsPath(std::string_view text) {
    if (text.size() < 3 || text.size() > kMaxManifestStringBytes) {
        return false;
    }
    const bool drive = (text[0] >= 'A' && text[0] <= 'Z') || (text[0] >= 'a' && text[0] <= 'z');
    if (!drive || text[1] != ':' || (text[2] != '\\' && text[2] != '/')) {
        return false;
    }
    for (const char character : text) {
        const unsigned char value = static_cast<unsigned char>(character);
        if (value < 0x20 || value == 0x7F) {
            return false;
        }
    }
    return IsValidUtf8(text);
}

}  // namespace

BattleNetDiscovery DiscoverBattleNetProducts(std::string_view bytes) {
    BattleNetDiscovery result;
    if (bytes.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::EmptyInput, 0};
        return result;
    }
    if (bytes.size() > kMaxManifestBytes) {
        result.outcome = ManifestOutcome{ManifestStatus::TooLarge, kMaxManifestBytes};
        return result;
    }

    WireReader reader(bytes);
    std::vector<Field> database;
    result.outcome = reader.Parse(database, 0);
    if (!result.outcome.ok()) {
        return result;
    }

    for (const Field& field : database) {
        if (field.wire_type != WireType::LengthDelimited) {
            continue;
        }
        // A length-delimited top-level field is a candidate record, and one whose payload is not a message is some
        // other blob the agent has no use for.
        WireReader record_reader(field.data);
        std::vector<Field> record;
        if (!record_reader.Parse(record, 1).ok()) {
            continue;
        }
        const Field* uid = FindStringField(record, 1);
        const Field* settings = FindStringField(record, 3);
        if (uid == nullptr || settings == nullptr || !IsProductCode(uid->data)) {
            continue;
        }
        WireReader settings_reader(settings->data);
        std::vector<Field> values;
        if (!settings_reader.Parse(values, 2).ok()) {
            continue;
        }
        const Field* path = FindStringField(values, 1);
        if (path == nullptr || !LooksLikeWindowsPath(path->data)) {
            continue;
        }
        BattleNetProduct product;
        product.uid = uid->data;
        product.install_path = path->data;
        result.products.push_back(std::move(product));
    }

    if (result.products.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
    }
    return result;
}

}  // namespace ce::frontend::agent
