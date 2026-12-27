#pragma once

// Which hooked addresses belonged to an image the loader has unloaded since the hook was written.
//
// A DLL that is unloaded and loaded again usually maps at the same base, with fresh bytes. The hook table's record of
// the old image then names an address CE no longer patches, and refusing "a second hook" there leaves the new image
// unobserved for the whole session (sl.dlss_g.dll at Streamline's startup, session 20261227_195808).

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ce::inline_hook {

// Its lock is a leaf: the loader notification takes it under the loader lock, so nothing here calls the loader, logs
// or takes another CE lock.
class DepartedHookTargets {
public:
    // A hook is being written to `target` in the image mapped there now.
    void NoteHooked(const void* target) {
        const Guard guard(lock_);
        if (Entry* entry = Find(target)) {
            entry->departed = false;
        } else {
            entries_.push_back({target, false});
        }
    }

    // The loader unloaded the image at [base, base + size).
    void NoteImageUnloaded(const void* base, size_t size) {
        const auto begin = reinterpret_cast<uintptr_t>(base);
        const Guard guard(lock_);
        for (Entry& entry : entries_) {
            const auto address = reinterpret_cast<uintptr_t>(entry.target);
            if (address >= begin && address - begin < size) {
                entry.departed = true;
            }
        }
    }

    bool HasDeparted(const void* target) {
        const Guard guard(lock_);
        const Entry* const entry = Find(target);
        return entry && entry->departed;
    }

private:
    struct Entry {
        const void* target;
        bool departed;
    };
    class Guard {
    public:
        explicit Guard(SRWLOCK& lock) : lock_(lock) { AcquireSRWLockExclusive(&lock_); }
        ~Guard() { ReleaseSRWLockExclusive(&lock_); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

    private:
        SRWLOCK& lock_;
    };

    Entry* Find(const void* target) {
        const auto it = std::find_if(entries_.begin(), entries_.end(),
                                     [target](const Entry& entry) { return entry.target == target; });
        return it == entries_.end() ? nullptr : &*it;
    }

    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<Entry> entries_;  // one per address ever hooked
};

}  // namespace ce::inline_hook
