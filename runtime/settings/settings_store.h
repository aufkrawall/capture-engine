#pragma once

// Transactional owner of config.ini (llm-wiki/library/03 "Settings", 04 "runtime/settings").
//
// Readers take immutable snapshots. A commit applies typed edits to the file's own text, so comments,
// order, unknown lines and the line endings of untouched lines stay byte for byte; the candidate is
// validated with the production loader; the file is then replaced through settings_file_writer.h: atomically (temp
// file in the same directory, MoveFileEx with write-through) where the folder allows it, and otherwise rewritten in
// place behind a per-user undo journal (Program Files, unelevated: setup grants Modify on the file, not the folder). External edits are picked up by Poll with the debounce and
// coherent-read rules of configuration_state.h, and a candidate that validates with errors keeps the
// published snapshot.
//
// Threads: Current, Revision and Value may be called from any thread. Poll, NextPollDelayMs, TakeRejection
// and Commit are serialized against each other.

#include "common/config/config.h"
#include "common/config/config_diagnostics.h"
#include "common/config/config_ini_reader.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ce::runtime {

// One change to config.ini. Section and key match the way a lookup does (case-insensitive, blanks around
// them ignored). An empty optional value removes the key; a value is one line of UTF-8 text. `removeSection` removes
// every section of that name instead, header and list lines included (config_ini_edit.h, RemoveIniSection); its key
// and value are not read.
struct SettingsEdit {
    std::string section;
    std::string key;
    std::optional<std::string> value;
    bool removeSection = false;
};

enum class CommitStatus { Committed, Invalid, Conflict, IoError };

struct CommitResult {
    CommitStatus status = CommitStatus::IoError;
    // Invalid: why (the errors, and the warnings of the candidate). Committed: the candidate's warnings.
    // Conflict and IoError: one error entry describing the failure.
    ConfigDiagnostics diagnostics;
    uint64_t revision = 0;  // the revision after the call: new on Committed, unchanged otherwise
};

class SettingsStore {
public:
    // `path` is the config.ini file; a missing file gets the default template (CreateDefaultConfig). When the folder
    // refuses the new file (Program Files, unelevated), `restoreMissingFile` - when given - is asked to create it with
    // more rights (the elevation service) and returns its Windows status. A file that still does not exist leaves the
    // template's settings published all the same (LoadDefaultConfigTemplate). The first Poll logs the outcome, once
    // (the log does not exist yet here).
    // `nowMs` is a monotonic clock in milliseconds (GetTickCount64 when null). `journalDirectory` is where an in-place
    // rewrite keeps its undo journal (empty: this user's %LOCALAPPDATA%\CaptureEngine\settings-journal); construction
    // rolls back a rewrite a crash interrupted before the first read.
    SettingsStore(std::wstring path, uint64_t (*nowMs)() noexcept = nullptr,
                  std::function<unsigned long()> restoreMissingFile = {}, std::wstring journalDirectory = {});
    ~SettingsStore();
    SettingsStore(const SettingsStore&) = delete;
    SettingsStore& operator=(const SettingsStore&) = delete;

    // The published settings. The snapshot never changes; a later publish replaces the pointer.
    std::shared_ptr<const AppConfig> Current() const;
    // Bumps on every published snapshot (external edit or commit). Starts at 1.
    uint64_t Revision() const;
    // The stored text of a key (UTF-8, quotes removed as the loader does), not the default. Nullopt when absent.
    std::optional<std::string> Value(std::string_view section, std::string_view key) const;
    // Every key the published file stores, in file order, with the text Value would answer. The enumeration lives in
    // common/config (IniStoredValues), so a document and a lookup cannot disagree about what the file holds.
    std::vector<ce::config_text::IniStoredValue> StoredValues() const;
    // One read of the published settings for an answer that must describe one state: the settings, the file's keys and
    // the revision come from one locked read, so a commit landing between them cannot produce a document that mixes
    // two revisions. `config` is never null: the store publishes one at construction.
    struct Published {
        std::shared_ptr<const AppConfig> config;
        std::vector<ce::config_text::IniStoredValue> stored;
        uint64_t revision = 0;
    };
    Published ReadPublished() const;
    // The settings file this store manages, as UTF-8.
    std::string Path() const;

    // Checks the file for external edits. True when a new snapshot was published. A stable external edit that
    // validates with errors is refused: the published snapshot stays, and TakeRejection reports it.
    bool Poll();
    // Milliseconds until the next Poll can publish a change (0 when a check is due).
    uint32_t NextPollDelayMs() const;
    // The refusal of the last external edit Poll refused, once: nullopt when there is none to report.
    std::optional<std::string> TakeRejection();

    // True when the loader reads a key as a multi-line list (process_list, whitelist, ...): its entries are the lines
    // after the key, not one value, so Commit refuses every edit that touches one.
    static bool IsListKey(std::string_view key);
    // Pure, any thread: the production loader in diagnostic mode over the candidate, with a process name that
    // matches no profile. An error is an entry with kError severity; every rejected value is one.
    static ConfigDiagnostics Validate(const ce::config_text::IniDocument& candidate);
    // The same load, keeping what it resolved: an import preview reports the pasted document's profiles and their
    // injection route, which only the loader knows.
    static ConfigDiagnostics Validate(const ce::config_text::IniDocument& candidate, AppConfig& out);

    // Applies the edits to the file's text and validates the result. Conflict when the revision moved since
    // `baseRevision` or the file is no longer the text this store published. Invalid (file unchanged) for an
    // edit the file format cannot hold, a multi-line list key, a file that is not UTF-8, or a candidate with
    // errors. A commit that changes nothing writes nothing and keeps the revision.
    CommitResult Commit(const std::vector<SettingsEdit>& edits, uint64_t baseRevision);
    // What Commit would return for the same edits and revision, without writing or publishing anything: validation
    // for a client thread before it admits a commit. Serialized with Poll, NextPollDelayMs, TakeRejection and Commit.
    CommitResult Check(const std::vector<SettingsEdit>& edits, uint64_t baseRevision) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ce::runtime
