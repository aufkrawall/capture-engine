#pragma once

// config.ini text encoding.
//
// config.ini is created from a UTF-8 template, and current Windows editors
// (Notepad since Windows 10 1903) save UTF-8. The loader reads it through the
// ANSI profile API, and the rest of CaptureEngine treats configuration strings
// as active-code-page text (std::filesystem::path(std::string), the ANSI file
// APIs, process and window names). A non-ASCII value in a UTF-8 file therefore
// reached those consumers as mojibake: output_dir=D:\Aufnahmen\Spiele Ü
// created (or failed to create) a differently named folder, and profile
// process or window names never matched.
//
// Values read from a UTF-8 config are converted to the active code page at the
// read boundary. An ANSI-saved config (whose non-ASCII bytes are not valid
// UTF-8) is left exactly as before. Section and key names travel in the active
// code page too: the ones ReadIniSectionNames returns are what ReadIniValue
// expects back.

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "config_ini_reader.h"

namespace ce::config_text {

bool HasUtf8Bom(std::string_view bytes);
// The text of a buffer that starts with a UTF-16 BOM - FF FE (little-endian) or FE FF (big-endian), the two the
// profile API detects - with the BOM excluded. False, and `text` untouched, when the buffer carries no BOM: the profile
// API reads such a file as active-code-page text, and so does the caller. A reader that took a UTF-16 buffer for ANSI
// text would see the BOM and a NUL after every character, so no header would match and every value would answer its
// default.
bool DecodeUtf16Bom(std::string_view bytes, std::wstring* text);
bool ContainsNonAscii(std::string_view bytes);
// Strict UTF-8: rejects overlong forms, surrogates, code points above U+10FFFF
// and truncated sequences.
bool IsValidUtf8(std::string_view bytes);
// A file is UTF-8 when it carries the BOM, or when it has non-ASCII bytes and
// all of them form valid UTF-8 (ANSI text practically never does).
bool IsUtf8ConfigText(std::string_view fileBytes);

// Converts UTF-8 to `codePage`. Characters the code page cannot represent
// become '?'; *lossy reports whether that happened.
std::string Utf8ToCodePage(std::string_view utf8, unsigned codePage, bool* lossy = nullptr);

// A parse cached under (write time, size) alone can miss a rewrite that keeps
// both: file times are only as fine as the file system's clock tick (up to
// ~16 ms on NTFS, 2 s on FAT). A file last written less than
// kRacyFileTimestampWindow100ns before `now100ns` (or "in the future", as on a
// share with a skewed clock) is therefore racy: its cached parse is confirmed
// against the file's bytes before it is served. Both arguments are FILETIME
// values (100 ns units).
inline constexpr uint64_t kRacyFileTimestampWindow100ns = 25'000'000;  // 2.5 s, above FAT's 2 s granularity
bool IsRacyFileTimestamp(uint64_t lastWrite100ns, uint64_t now100ns);

// GetPrivateProfileStringA semantics, answered in the active code page. A UTF-8
// file (cached parse, keyed by file time and size) is read from its own bytes
// by config_ini_reader: the profile API's CP_ACP round trip is lossless only on
// single-byte code pages and mangles UTF-8 on Japanese, Chinese and Korean
// systems. An ANSI file still goes through the profile API unchanged.
// `*lossy` (optional) reports a value the code page could not represent.
std::string ReadIniValue(const std::string& path, const char* section, const char* key, const char* defaultValue,
                         bool* lossy = nullptr);
// ReadIniValue with the code page injected (tests force a DBCS code page).
std::string ReadIniValueForCodePage(const std::string& path, const char* section, const char* key,
                                    const char* defaultValue, unsigned codePage, bool* lossy = nullptr);
// The same lookup over a parsed UTF-8 document (what a UTF-8 file's answer is made of), for a
// caller that holds the document itself rather than a path.
std::string ReadIniValueFromDocument(const IniDocument& document, const char* section, const char* key,
                                     const char* defaultValue, unsigned codePage, bool* lossy = nullptr);
// Monotonic count of config reads that could not read the file's bytes (sharing
// violation, access denied, vanished). A caller compares it around a load to tell
// a coherent read from one that silently fell back to defaults.
uint64_t ConfigReadFailureCount();
// Reads (and caches) the whole file now; false when its bytes are unavailable.
bool PrimeConfigDocument(const std::string& path);
// The cached parse of a UTF-8 file; null for an ANSI file or when the bytes are unavailable.
std::shared_ptr<const IniDocument> ReadUtf8ConfigDocument(const std::string& path);
// GetPrivateProfileSectionNamesA / GetPrivateProfileSectionA equivalents over
// the same UTF-8-aware path.
std::vector<std::string> ReadIniSectionNames(const std::string& path);
bool ReadIniSectionLines(const std::string& path, const std::string& section, std::vector<std::string>* lines);

}  // namespace ce::config_text
