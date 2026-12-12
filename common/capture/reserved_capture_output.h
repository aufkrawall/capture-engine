#pragma once

#include "inflight_journal.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ce::capture_output {

// The prefixes of the staging names a recording (video or audio-only) and a saved replay are written under until they
// are published. A file still carrying one is not finished: the Library shows it as being written
// (frontend/webui/webui_library_api.h kStagingPrefixes, which a test keeps equal to these).
inline constexpr wchar_t kRecordingStagingPrefix[] = L"capture_stage";
inline constexpr wchar_t kReplayStagingPrefix[] = L"capture_replay_stage";

struct OutputNameSeed {
    uint64_t utcMilliseconds = 0;
    uint32_t processId = 0;
    uint64_t sequence = 0;
};

// Fresh name seed for an output publication. Several outputs produced from one
// capture share a seed so their published names differ only by extension.
OutputNameSeed MakeOutputNameSeed();

// Derives the collision-safe filename prefix for recording output: when an application
// profile name is provided, sanitizes it (replacing illegal characters, trimming whitespace,
// capping length) and replaces "capture" with the profile name. Falls back to defaultPrefix
// (e.g. L"capture" or L"capture_audio") when profileName is empty. profileName is UTF-8.
std::wstring RecordingOutputPrefix(const std::string& profileName, const std::wstring& defaultPrefix);

// Expands %VIDEOS%, %DOCUMENTS% (Windows library folders, wherever they were
// moved) and %VAR% environment references in a configured directory. Undefined
// references are left in place.
std::wstring ExpandConfiguredPathReferences(const std::wstring& value);

// The runtime package directory: the directory of the binary this code runs in, not of the client executable.
std::filesystem::path GetPackageDirectory();
std::filesystem::path ResolveCaptureDirectory(const std::string& configuredDirectory,
                                              const std::filesystem::path& executableDirectory);

// A reservation owns its file from CREATE_NEW to publication through one handle that holds DELETE access and shares
// only read and write. Nothing else can delete, replace or rename the file meanwhile, and nothing that refuses to share
// delete access can even open it - so no reader (Explorer, a thumbnailer, a scanner) can be holding the file in a way
// that makes the final rename fail. The rename and the cleanup go through that same handle.
class ReservedCaptureOutput {
public:
    // The share mode every writer of a reserved file opens it with: the reservation holds DELETE access, so an open
    // that does not share delete fails with ERROR_SHARING_VIOLATION.
    static constexpr DWORD kWriterShareMode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

    ReservedCaptureOutput() = default;
    ~ReservedCaptureOutput();

    ReservedCaptureOutput(const ReservedCaptureOutput&) = delete;
    ReservedCaptureOutput& operator=(const ReservedCaptureOutput&) = delete;
    ReservedCaptureOutput(ReservedCaptureOutput&& other) noexcept;
    ReservedCaptureOutput& operator=(ReservedCaptureOutput&& other) noexcept;

    static ReservedCaptureOutput Reserve(const std::filesystem::path& directory, const std::wstring& prefix,
                                         const std::wstring& extension);
    static ReservedCaptureOutput ReserveForTesting(const std::filesystem::path& directory, const std::wstring& prefix,
                                                   const std::wstring& extension, const OutputNameSeed& seed);

    explicit operator bool() const {
        return reservationHandle_ != INVALID_HANDLE_VALUE && !path_.empty();
    }

    const std::filesystem::path& Path() const {
        return path_;
    }
    std::string Utf8Path() const;

    // Validate the CREATE_NEW placeholder before the writer opens it (with kWriterShareMode). The reservation
    // handle remains open for the writer's entire lifetime so the path cannot be
    // deleted or replaced between validation, open, and final publication.
    bool ReleaseToWriter();

    // The writer has flushed and closed the final file successfully. Ownership cleanup
    // is disabled, but the path remains available for post-mux probing and diagnostics.
    void Publish();

    // Releases the delete-blocking reservation handle when the writer exits while the staging file still requires
    // recording recovery (for example, a finalized local spool could not be replayed onto an offline network share
    // yet, or finalization failed before writing the container index). Keeps the InFlightJournal entry active.
    void KeepStagingForRecovery();

    // Replace the owned zero-byte placeholder with a completely written and closed
    // staging reservation. Both identities are checked before their delete-blocking
    // handles are closed for the atomic ReplaceFile operation.
    bool CommitStagingFile(ReservedCaptureOutput& staging);

    // Atomically rename this completely written staging reservation to a fresh,
    // collision-safe output name. Unlike CommitStagingFile(), this does not expose a
    // zero-byte final-extension placeholder while a slow encoder is still running.
    // The rename goes through the reservation handle, so another open of the file cannot
    // make it fail. On failure the reservation still holds the file under its staging
    // name; the caller decides with Publish() or KeepStagingForRecovery().
    bool PublishToNewPath(const std::filesystem::path& directory, const std::wstring& prefix,
                          const std::wstring& extension);

    // Same publication with a caller-supplied name seed, so that two outputs
    // encoded from one capture are published under one name and differ only by
    // extension. Distinct extensions cannot collide under a shared seed.
    bool PublishToNewPathWithSeed(const std::filesystem::path& directory, const std::wstring& prefix,
                                  const std::wstring& extension, const OutputNameSeed& seed);
    bool PublishToNewPathForTesting(const std::filesystem::path& directory, const std::wstring& prefix,
                                    const std::wstring& extension, const OutputNameSeed& seed);

    // Removes the output only if its current Windows file identity still matches the
    // placeholder created by this reservation.
    bool CleanupOwnedFile();

    // Records this unpublished file in `journal` until it is published, committed or removed, so a writer that dies
    // first leaves an entry the recording recovery finds (inflight_journal.h). False when nothing was recorded.
    bool TrackInFlight(const InFlightJournal& journal);

private:
    struct FileIdentity {
        DWORD volumeSerial = 0;
        uint64_t fileIndex = 0;
        bool valid = false;
    };

    static ReservedCaptureOutput ReserveWithSeed(const std::filesystem::path& directory, const std::wstring& prefix,
                                                 const std::wstring& extension, const OutputNameSeed& seed);
    static bool QueryIdentity(HANDLE handle, FileIdentity& identity);
    bool CurrentPathMatchesReservation() const;
    bool RenameThroughReservation(const std::filesystem::path& target) const;
    void ForgetInFlight();
    void Reset() noexcept;

    std::filesystem::path path_;
    HANDLE reservationHandle_ = INVALID_HANDLE_VALUE;
    FileIdentity identity_;
    bool published_ = false;
    std::filesystem::path inFlightJournal_;  // the journal directory while this file has an entry; empty otherwise
};

}  // namespace ce::capture_output
