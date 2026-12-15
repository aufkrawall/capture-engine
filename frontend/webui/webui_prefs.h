// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// UI preferences (llm-wiki/webui.md, invariant 5.7).
//
// The origin changes every launch (ephemeral port plus a per-launch path prefix), so localStorage would be
// a different bucket each time: the preferences live in a file next to the cache instead, owned by the
// server and read/written through the prefs route. Only a few values are stored, and each has a closed set
// of accepted spellings - a file a user edited by hand must not be able to make the UI unusable.

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace ce::frontend::webui {

struct UiPreferences {
    std::string theme = "system";    // system|dark|light
    std::string sidebar = "auto";    // auto|rail|full
    std::string last_page = "home";  // a page id from the navigation
    // basic|advanced: whether the settings pages show their advanced rows (the top bar's "Advanced" switch).
    std::string settings_detail = "basic";
    // all|local|off: which captures get a picture in the Library and on Home; `local` leaves out network drives.
    std::string thumbnails = "all";
    // The Games page: which of its two lists is open (mine|find), and how each is sorted.
    std::string games_view = "mine";
    std::string games_sort = "name";  // name|added|injection|capture
    std::string find_sort = "name";   // name|store|new
    // Server-owned last-visited folders for the native file/folder pickers. Persisted on disk beside the view
    // preferences, never exposed to or writable by /api/v1/prefs.
    std::string last_folder_dir;
    std::string last_program_dir;
    std::string last_dll_dir;
};

// Reads a prefs document from the browser (only view fields; picker folders are ignored). Unknown fields are ignored,
// an unsupported value falls back to the default and `valid` is set to false so the caller can log it. False means the
// document itself was not an object.
bool ParseUiPreferences(std::string_view json, UiPreferences& out, bool& valid);
// Reads a prefs document from disk, including server-owned picker folders.
bool ParseUiPreferencesFromDisk(std::string_view json, UiPreferences& out, bool& valid);

// Applies a document that may carry only the fields the page changed: an absent field keeps what `inout` already
// holds, so two tabs cannot wipe each other's choice and a single-key PUT does not reset the rest.
bool MergeUiPreferences(std::string_view json, UiPreferences& inout, bool& valid);
// Browser-facing view preferences JSON (never exposes local picker paths).
std::string SerializeUiPreferences(const UiPreferences& prefs);
// Full preferences JSON for disk persistence, including server-owned picker folders.
std::string SerializeUiPreferencesForDisk(const UiPreferences& prefs);

// True for the page ids the navigation knows. The server refuses to store anything else.
bool IsKnownPageId(std::string_view page);

class PreferencesStore {
public:
    virtual ~PreferencesStore() = default;
    virtual bool Load(UiPreferences& out) = 0;
    virtual bool Save(const UiPreferences& prefs) = 0;
    // Atomically loads, runs `mutator(prefs)`, and saves when `mutator` returns true. Returns false only if Save fails.
    virtual bool Update(const std::function<bool(UiPreferences&)>& mutator) {
        UiPreferences prefs;
        if (!Load(prefs))
            prefs = UiPreferences{};
        if (!mutator(prefs))
            return true;
        return Save(prefs);
    }
};

// For tests and for the fixture server: no file system, no failure modes.
class MemoryPreferencesStore : public PreferencesStore {
public:
    explicit MemoryPreferencesStore(UiPreferences initial = {}) : prefs_(std::move(initial)) {}
    bool Load(UiPreferences& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        out = prefs_;
        return true;
    }
    bool Save(const UiPreferences& prefs) override {
        std::lock_guard<std::mutex> lock(mutex_);
        prefs_ = prefs;
        return true;
    }
    bool Update(const std::function<bool(UiPreferences&)>& mutator) override {
        std::lock_guard<std::mutex> lock(mutex_);
        UiPreferences copy = prefs_;
        if (!mutator(copy))
            return true;
        prefs_ = std::move(copy);
        return true;
    }
    UiPreferences prefs() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return prefs_;
    }

private:
    mutable std::mutex mutex_;
    UiPreferences prefs_;
};

}  // namespace ce::frontend::webui
