// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_xml.h"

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

// A name longer than this is not a launcher manifest's element or attribute. It keeps the tree's per-node cost
// bounded independently of how many bytes the input spends on one name.
constexpr size_t kMaxXmlNameBytes = 256;

// A reference longer than this cannot be one of the five predefined entities or a numeric character reference, so the
// scan stops instead of consuming the rest of the document looking for a ';'.
constexpr size_t kMaxReferenceBytes = 12;

bool IsXmlSpace(char character) {
    return character == ' ' || character == '\t' || character == '\r' || character == '\n';
}

// The ASCII half of the XML name rules, with every byte of a multi-byte UTF-8 sequence accepted as a name character:
// a manifest that spells an element in another script must not be refused for that, and the bytes were validated as
// UTF-8 before the parse started.
bool IsNameStart(unsigned char character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_' ||
           character == ':' || character >= 0x80;
}

bool IsNameChar(unsigned char character) {
    return IsNameStart(character) || (character >= '0' && character <= '9') || character == '-' || character == '.';
}

char ToLowerAscii(char character) {
    if (character >= 'A' && character <= 'Z') {
        return static_cast<char>(character - 'A' + 'a');
    }
    return character;
}

// Encodes one code point as UTF-8. The caller has already refused the values that are not characters, so this cannot
// produce a sequence the agent would hand on as invalid UTF-8.
void AppendUtf8(std::string& out, uint32_t code_point) {
    if (code_point < 0x80) {
        out.push_back(static_cast<char>(code_point));
    } else if (code_point < 0x800) {
        out.push_back(static_cast<char>(0xC0u | (code_point >> 6)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    } else if (code_point < 0x10000) {
        out.push_back(static_cast<char>(0xE0u | (code_point >> 12)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (code_point >> 18)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
    }
}

// Recursive descent over the subset described in the header. The only external entity that exists here is the one
// the caller already holds, so the parser cannot reach anything but its own buffer, and it holds no state between
// documents.
class XmlParser {
public:
    explicit XmlParser(std::string_view text) : text_(text) {}

    ManifestOutcome Parse(XmlNode& root) {
        SkipMisc();
        if (failed()) {
            return Outcome();
        }
        if (at_end() || text_[pos_] != '<') {
            Fail(ManifestStatus::Malformed);  // no root element at all
            return Outcome();
        }
        XmlNode parsed;
        if (!ParseElement(parsed, 1)) {
            return Outcome();
        }
        SkipMisc();
        if (failed()) {
            return Outcome();
        }
        if (!at_end()) {
            Fail(ManifestStatus::Malformed);  // a second root, or text outside the root element
            return Outcome();
        }
        root = std::move(parsed);
        return ManifestOutcome{ManifestStatus::Ok, pos_};
    }

private:
    ManifestOutcome Outcome() const { return ManifestOutcome{status_, error_offset_}; }

    void Fail(ManifestStatus status) {
        if (status_ == ManifestStatus::Ok) {
            status_ = status;
            error_offset_ = pos_;
        }
    }

    bool failed() const { return status_ != ManifestStatus::Ok; }
    bool at_end() const { return pos_ >= text_.size(); }

    // `pos_` never passes the end of the buffer, so the subtraction cannot wrap.
    bool StartsWith(std::string_view literal) const {
        return text_.size() - pos_ >= literal.size() && text_.compare(pos_, literal.size(), literal) == 0;
    }

    bool StartsWithIgnoreCase(std::string_view literal) const {
        if (text_.size() - pos_ < literal.size()) {
            return false;
        }
        for (size_t index = 0; index < literal.size(); ++index) {
            if (ToLowerAscii(text_[pos_ + index]) != ToLowerAscii(literal[index])) {
                return false;
            }
        }
        return true;
    }

    // Returns whether it consumed anything, which is how the element parser tells `<a b="1">` from `<ab="1">`.
    bool SkipSpaces() {
        const size_t start = pos_;
        while (!at_end() && IsXmlSpace(text_[pos_])) {
            ++pos_;
        }
        return pos_ != start;
    }

    // Everything allowed outside the root element: whitespace, comments and processing instructions. A DOCTYPE is
    // refused here, before any other production can look at it, because it is the one construct that can name an
    // external entity; the header carries the reasoning.
    void SkipMisc() {
        while (!failed()) {
            if (SkipSpaces()) {
                continue;
            }
            if (at_end()) {
                return;
            }
            if (text_[pos_] != '<') {
                Fail(ManifestStatus::Malformed);  // character data outside the root element
                return;
            }
            if (StartsWith("<!--")) {
                SkipComment();
                continue;
            }
            if (StartsWith("<?")) {
                SkipProcessingInstruction();
                continue;
            }
            if (StartsWith("<!")) {
                Fail(StartsWithIgnoreCase("<!doctype") ? ManifestStatus::DoctypeRefused : ManifestStatus::Malformed);
                return;
            }
            return;
        }
    }

    void SkipComment() {
        pos_ += 4;  // "<!--"
        while (!at_end()) {
            if (StartsWith("-->")) {
                pos_ += 3;
                return;
            }
            ++pos_;
        }
        Fail(ManifestStatus::Malformed);  // a comment that was never closed
    }

    void SkipProcessingInstruction() {
        pos_ += 2;  // "<?"
        while (!at_end()) {
            if (StartsWith("?>")) {
                pos_ += 2;
                return;
            }
            ++pos_;
        }
        Fail(ManifestStatus::Malformed);  // an instruction that was never closed
    }

    bool ParseName(std::string& out) {
        out.clear();
        if (at_end() || !IsNameStart(static_cast<unsigned char>(text_[pos_]))) {
            Fail(ManifestStatus::Malformed);
            return false;
        }
        while (!at_end() && IsNameChar(static_cast<unsigned char>(text_[pos_]))) {
            out.push_back(text_[pos_++]);
            if (out.size() > kMaxXmlNameBytes) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
        }
        return true;
    }

    bool ParseAttributeValue(std::string& out) {
        if (at_end()) {
            Fail(ManifestStatus::Malformed);
            return false;
        }
        const char quote = text_[pos_];
        if (quote != '"' && quote != '\'') {
            Fail(ManifestStatus::Malformed);  // an unquoted value is not XML
            return false;
        }
        ++pos_;
        out.clear();
        while (true) {
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // the quote was never closed
                return false;
            }
            const char character = text_[pos_];
            if (character == quote) {
                ++pos_;
                return true;
            }
            if (character == '<') {
                Fail(ManifestStatus::Malformed);  // a raw '<' is not allowed in a value
                return false;
            }
            if (character == '&') {
                if (!ParseEntity(out)) {
                    return false;
                }
            } else {
                out.push_back(character);
                ++pos_;
            }
            if (out.size() > kMaxManifestStringBytes) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
        }
    }

    // `#123` or `#x1F`. Zero, the surrogate range and everything above U+10FFFF are refused: they are not characters
    // an XML document may name, and encoding them anyway would put invalid UTF-8 into the agent's output. The
    // accumulator is 64 bits wide so that a long digit run cannot wrap into a small value that would then be accepted.
    static bool ParseCodePoint(std::string_view digits, uint32_t& out) {
        if (digits.empty()) {
            return false;
        }
        uint32_t base = 10;
        if (digits.front() == 'x' || digits.front() == 'X') {
            base = 16;
            digits.remove_prefix(1);
            if (digits.empty()) {
                return false;
            }
        }
        uint64_t value = 0;
        for (const char character : digits) {
            uint64_t digit = 0;
            if (character >= '0' && character <= '9') {
                digit = static_cast<uint64_t>(character - '0');
            } else if (base == 16 && character >= 'a' && character <= 'f') {
                digit = static_cast<uint64_t>(character - 'a' + 10);
            } else if (base == 16 && character >= 'A' && character <= 'F') {
                digit = static_cast<uint64_t>(character - 'A' + 10);
            } else {
                return false;
            }
            value = value * base + digit;
            if (value > 0x10FFFFu) {
                return false;
            }
        }
        if (value == 0 || (value >= 0xD800u && value <= 0xDFFFu)) {
            return false;
        }
        out = static_cast<uint32_t>(value);
        return true;
    }

    // One reference at `pos_`. Only the five predefined entities and numeric references exist in a document without a
    // DTD, so every other name is refused: an entity the reader cannot resolve must not silently become nothing, and
    // a caller that sees a refusal can still tell the document was not the manifest it expected.
    bool ParseEntity(std::string& out) {
        ++pos_;  // '&'
        const size_t name_start = pos_;
        while (!at_end() && text_[pos_] != ';') {
            if (pos_ - name_start > kMaxReferenceBytes) {
                Fail(ManifestStatus::Malformed);
                return false;
            }
            ++pos_;
        }
        if (at_end()) {
            Fail(ManifestStatus::Malformed);  // a reference that was never closed
            return false;
        }
        const std::string_view name = text_.substr(name_start, pos_ - name_start);
        ++pos_;  // ';'
        if (name == "lt") {
            out.push_back('<');
            return true;
        }
        if (name == "gt") {
            out.push_back('>');
            return true;
        }
        if (name == "amp") {
            out.push_back('&');
            return true;
        }
        if (name == "quot") {
            out.push_back('"');
            return true;
        }
        if (name == "apos") {
            out.push_back('\'');
            return true;
        }
        if (!name.empty() && name.front() == '#') {
            uint32_t code_point = 0;
            if (!ParseCodePoint(name.substr(1), code_point)) {
                Fail(ManifestStatus::Malformed);
                return false;
            }
            AppendUtf8(out, code_point);
            return true;
        }
        Fail(ManifestStatus::Malformed);
        return false;
    }

    bool ParseCData(XmlNode& node) {
        pos_ += 9;  // "<![CDATA["
        while (true) {
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // a section that was never closed
                return false;
            }
            if (StartsWith("]]>")) {
                pos_ += 3;
                return true;
            }
            node.text.push_back(text_[pos_++]);
            if (node.text.size() > kMaxManifestStringBytes) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
        }
    }

    bool ParseElement(XmlNode& node, size_t depth) {
        if (depth > kMaxManifestDepth) {
            Fail(ManifestStatus::LimitExceeded);
            return false;
        }
        // One budget for the whole tree, not one for elements and a second for attributes: an element spends an
        // entry here and an attribute spends the same counter below, so whatever the input the tree it builds holds
        // at most kMaxManifestEntries nodes.
        if (++entries_ > kMaxManifestEntries) {
            Fail(ManifestStatus::LimitExceeded);
            return false;
        }
        // '<' is at `pos_`.
        ++pos_;
        if (!ParseName(node.name)) {
            return false;
        }
        while (true) {
            const bool spaced = SkipSpaces();
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // the tag was never closed
                return false;
            }
            if (text_[pos_] == '/') {
                ++pos_;
                if (at_end() || text_[pos_] != '>') {
                    Fail(ManifestStatus::Malformed);
                    return false;
                }
                ++pos_;
                return true;  // an empty-element tag: no content and no closing tag
            }
            if (text_[pos_] == '>') {
                ++pos_;
                return ParseContent(node, depth);
            }
            if (!spaced) {
                Fail(ManifestStatus::Malformed);  // the name continues, so this is not an attribute
                return false;
            }
            XmlAttribute attribute;
            if (!ParseName(attribute.name)) {
                return false;
            }
            SkipSpaces();
            if (at_end() || text_[pos_] != '=') {
                Fail(ManifestStatus::Malformed);
                return false;
            }
            ++pos_;
            SkipSpaces();
            if (!ParseAttributeValue(attribute.value)) {
                return false;
            }
            // An attribute is a node of the tree, so it spends the same entry counter an element spends. Without this
            // an element could carry a quarter of a million one-byte attributes inside the byte cap and the tree
            // would be several times the file, which is exactly the bound discovery_manifest.h states. The spend
            // comes before the per-element cap below, so a 65th attribute consumes an entry and is then refused:
            // both the shared budget and the per-element cap report LimitExceeded.
            if (++entries_ > kMaxManifestEntries) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
            // The duplicate check below compares the new name against every attribute the element already holds.
            // Counting alone would leave that quadratic in the whole entry budget (one element can hold all of it),
            // so the per-element cap is what makes the cost fixed. With the shared budget the entry cap binds well
            // before the byte cap: the worst document is 252 elements of 64 attributes (2016 comparisons each) plus
            // one of 3, so the whole duplicate check is at most 508,035 comparisons. A launcher manifest never comes
            // near it.
            if (node.attributes.size() >= kMaxXmlAttributesPerElement) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
            for (const XmlAttribute& existing : node.attributes) {
                if (existing.name == attribute.name) {
                    Fail(ManifestStatus::Malformed);  // two values for one name would make a lookup ambiguous
                    return false;
                }
            }
            node.attributes.push_back(std::move(attribute));
        }
    }

    bool ParseContent(XmlNode& node, size_t depth) {
        while (true) {
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // the element was never closed
                return false;
            }
            const char character = text_[pos_];
            if (character == '<') {
                if (StartsWith("</")) {
                    pos_ += 2;
                    std::string closing;
                    if (!ParseName(closing)) {
                        return false;
                    }
                    SkipSpaces();
                    if (at_end() || text_[pos_] != '>') {
                        Fail(ManifestStatus::Malformed);
                        return false;
                    }
                    ++pos_;
                    if (closing != node.name) {
                        Fail(ManifestStatus::Malformed);  // the tags do not pair up
                        return false;
                    }
                    return true;
                }
                if (StartsWith("<!--")) {
                    SkipComment();
                    if (failed()) {
                        return false;
                    }
                    continue;
                }
                if (StartsWith("<![CDATA[")) {
                    if (!ParseCData(node)) {
                        return false;
                    }
                    continue;
                }
                if (StartsWith("<?")) {
                    SkipProcessingInstruction();
                    if (failed()) {
                        return false;
                    }
                    continue;
                }
                if (StartsWith("<!")) {
                    const bool doctype = StartsWithIgnoreCase("<!doctype");
                    Fail(doctype ? ManifestStatus::DoctypeRefused : ManifestStatus::Malformed);
                    return false;
                }
                XmlNode child;
                if (!ParseElement(child, depth + 1)) {
                    return false;
                }
                node.children.push_back(std::move(child));
                continue;
            }
            if (character == '&') {
                if (!ParseEntity(node.text)) {
                    return false;
                }
            } else {
                if (character == ']' && StartsWith("]]>")) {
                    Fail(ManifestStatus::Malformed);  // "]]>" outside a CDATA section is not character data
                    return false;
                }
                node.text.push_back(character);
                ++pos_;
            }
            if (node.text.size() > kMaxManifestStringBytes) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
        }
    }

    std::string_view text_;
    size_t pos_ = 0;
    size_t entries_ = 0;  // one per node of the tree: elements and attributes share it
    ManifestStatus status_ = ManifestStatus::Ok;
    size_t error_offset_ = 0;
};

}  // namespace

const XmlNode* XmlNode::Child(std::string_view wanted) const {
    for (const XmlNode& child : children) {
        if (child.name == wanted) {
            return &child;
        }
    }
    return nullptr;
}

const std::string* XmlNode::Attribute(std::string_view wanted) const {
    for (const XmlAttribute& attribute : attributes) {
        if (attribute.name == wanted) {
            return &attribute.value;
        }
    }
    return nullptr;
}

XmlDiscovery DiscoverXml(std::string_view bytes) {
    XmlDiscovery result;
    if (bytes.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::EmptyInput, 0};
        return result;
    }
    if (bytes.size() > kMaxManifestBytes) {
        result.outcome = ManifestOutcome{ManifestStatus::TooLarge, kMaxManifestBytes};
        return result;
    }
    // Validated once, up front: everything the parser copies into the tree is then a slice of valid UTF-8, which is
    // what the agent hands on to a launcher match.
    if (!IsValidUtf8(bytes)) {
        result.outcome = ManifestOutcome{ManifestStatus::NotUtf8, 0};
        return result;
    }
    XmlParser parser(bytes);
    result.outcome = parser.Parse(result.root);
    return result;
}

}  // namespace ce::frontend::agent
