#pragma once

// How config.ini's bytes are replaced (llm-wiki/configuration.md, "Writing config.ini").
//
// The preferred route is atomic: a temporary file beside the target, flushed, then MoveFileEx over it. That needs the
// right to create a file in the target's folder, which an unelevated process does not have under Program Files: setup
// grants Users Modify on config.ini itself and nothing on the folder, and the install folder must never become
// user-writable. When the folder refuses the temporary file (ERROR_ACCESS_DENIED), the writer rewrites the file in
// place, which needs only the rights the file grants. That rewrite is made recoverable with an undo journal: the
// file's previous text goes to a per-user journal first and is deleted once the new text is flushed, so a journal
// still present at the next start means a rewrite was cut short, and RecoverInterrupted puts the previous text back.
// A commit that was interrupted had not been reported as saved, so rolling it back keeps file and answer consistent.
//
// Every member is stateless apart from the two paths; the store calls them under its write mutex.

#include <string>
#include <string_view>

namespace ce::runtime {

enum class SettingsWriteRoute {
    None,              // nothing was written; `error` says why
    Replaced,          // temporary file renamed over the target (atomic)
    RewrittenInPlace,  // the folder took no new file; the target was rewritten through its own handle
};

struct SettingsWriteResult {
    SettingsWriteRoute route = SettingsWriteRoute::None;
    // None: the Windows error that stopped the write. RewrittenInPlace: the error the temporary file met (why the
    // atomic route was not available).
    unsigned long error = 0;
    // RewrittenInPlace only: false when the undo journal could not be written first (the rewrite went ahead without a
    // way back, which a crash in the middle of it would leave torn).
    bool journaled = false;
};

struct SettingsRecovery {
    bool found = false;      // a journal of this target was present
    bool restored = false;   // its previous text was written back and the journal removed
    unsigned long error = 0; // why a found journal could not be applied; it stays for the next start
};

class SettingsFileWriter {
public:
    // `target` is config.ini. `journalDirectory` holds the undo journal; empty means this user's
    // %LOCALAPPDATA%\CaptureEngine\settings-journal (DefaultJournalDirectory).
    SettingsFileWriter(std::wstring target, std::wstring journalDirectory);

    // Replaces the target's bytes with `text`. `previous` is the text the target holds now (the commit read it); it
    // is what the undo journal keeps for the in-place route.
    SettingsWriteResult Write(std::string_view text, std::string_view previous) const;

    // Rolls back a rewrite a crash interrupted. Call before the first read of the target.
    SettingsRecovery RecoverInterrupted() const;

    // The journal file this target uses (one per target path), empty when no journal folder is known.
    const std::wstring& JournalPath() const { return journal_; }

    static std::wstring DefaultJournalDirectory();

private:
    std::wstring target_;
    std::wstring journal_;
};

}  // namespace ce::runtime
