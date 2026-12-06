#pragma once

// Where one configuration load reads from.
//
// LoadConfig(path) and LoadConfigFromDocument(document) share one loader. The
// loader asks a ConfigSource for values, section names, section lines and the raw
// text; the source answers from a file or from an already parsed document:
//   - ForPath keeps the behavior LoadConfig always had: a UTF-8 file is answered
//     from the cached parse of its own bytes, an ANSI file goes through the Win32
//     profile API (config_text_encoding.h).
//   - ForDocument answers from the given IniDocument with the UTF-8 semantics of
//     config_ini_reader.h, converted to the active code page like every other
//     value the loader hands out.
// A source can also record what the loader looks at (config_unknown_keys.h).

#include <memory>
#include <string>
#include <vector>

#include "common/config/config_ini_reader.h"

class ConfigLookupTracker;

// One key line of the source, as the document spells it.
struct ConfigPresentKey {
    std::wstring section;
    std::wstring key;
};

class ConfigSource {
public:
    static ConfigSource ForPath(std::string path);
    // `document` must outlive the source (and come from ParseUtf8Ini or an edit of one).
    static ConfigSource ForDocument(const ce::config_text::IniDocument& document);

    // GetPrivateProfileString semantics (first matching section, first matching key,
    // matching quote pair stripped, trailing blanks of the default dropped), answered in
    // the active code page.
    std::string ReadValue(const char* section, const char* key, const char* defaultValue) const;
    // UTF-8 value form for process selectors and other Unicode identity text.
    // All other config strings remain in the active code page for compatibility.
    std::string ReadValueUtf8(const char* section, const char* key, const char* defaultValue) const;
    // ReadValueUtf8 with the answer kept verbatim: no matching pair of outer quotes is removed
    // (LookupIniValueWideVerbatim). Only a key whose text is a command line uses it; every other key keeps the read
    // above, and the two differ in that one step.
    std::string ReadValueUtf8Verbatim(const char* section, const char* key, const char* defaultValue) const;
    // Every section header in file order, in the active code page.
    std::vector<std::string> SectionNames() const;
    // GetPrivateProfileSection: the first matching section's lines ("key=value", quotes kept).
    bool SectionLines(const std::string& section, std::vector<std::string>* lines) const;
    // The whole text for the loader's line-oriented passes (the whitelist lists, which
    // continue over several lines). False when a file cannot be read.
    bool RawText(std::string* text) const;

    // Lookup tracking for unknown-key detection. Every ReadValue is recorded while a tracker is
    // attached; Note/Declare/DeclareAnySection add keys a load may not have read this time
    // because another key's value gated them (see config_unknown_keys.h). No-ops without a tracker.
    void TrackWith(ConfigLookupTracker* tracker) { tracker_ = tracker; }
    void Note(const char* section, const char* key) const;
    void Declare(const char* section, const char* key) const { Note(section, key); }
    void DeclareAnySection(const char* key) const;
    // Every "key=value" line of the source with a non-empty key, in file order (duplicates included).
    std::vector<ConfigPresentKey> PresentKeys() const;

private:
    ConfigSource() = default;

    // The document a verbatim read answers from: this source's own document, the cached UTF-8 parse of the file, or -
    // for a file that is neither UTF-8 nor plain ASCII - the same text decoded from the encoding its BOM names: UTF-16
    // when it carries one, the active code page otherwise. Both are what the profile API reads, so the command line is
    // the file's own text in every encoding a config.ini is saved in. Null when the file's bytes cannot be read.
    const ce::config_text::IniDocument* VerbatimDocument() const;

    std::string path_;
    const ce::config_text::IniDocument* document_ = nullptr;
    mutable std::shared_ptr<const ce::config_text::IniDocument> utf8OrAsciiDocument_;
    mutable bool utf8OrAsciiDocumentAttempted_ = false;
    mutable std::shared_ptr<const ce::config_text::IniDocument> fallbackDocument_;
    mutable bool fallbackDocumentAttempted_ = false;
    ConfigLookupTracker* tracker_ = nullptr;
};
