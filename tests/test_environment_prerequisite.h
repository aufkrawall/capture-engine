#pragma once

// Machine prerequisites a unit test cannot take for granted everywhere: a writable HKCU and the Videos known
// folder. A restricted account (the process runs as a sandbox user while the profile belongs to another SID)
// gets ERROR_ACCESS_DENIED from RegCreateKeyExW under HKCU\Software, and a stripped environment resolves no
// Videos folder or cannot write into the one it resolves. The predicates report the absence; the guards turn
// it into a gtest skip that names the missing environment, so such a run reports "skipped" instead of a
// failure the code under test cannot cause. A normal desktop satisfies both and never skips.
//
// GTEST_SKIP() returns from the function it is written in, so a guard that has to end a test body is a macro:
// use CE_SKIP_IF_* as the first statement of the body, or the void form in a fixture SetUp, where gtest skips
// the body itself once the skip is recorded.

#include <gtest/gtest.h>

namespace ce::test_support {

// A throwaway volatile key under HKCU\Software could be created with write access and deleted again.
bool UserHiveIsWritable();

// FOLDERID_Videos resolves and a directory can be created in it.
bool VideosKnownFolderIsAvailable();

// Record the skip. Each one checks its own prerequisite first, so a SetUp on a normal desktop never skips.
void SkipIfUserHiveIsNotWritable();
void SkipIfVideosKnownFolderIsUnavailable();

}  // namespace ce::test_support

#define CE_SKIP_IF_USER_HIVE_IS_NOT_WRITABLE()                 \
    do {                                                       \
        if (!::ce::test_support::UserHiveIsWritable()) {       \
            ::ce::test_support::SkipIfUserHiveIsNotWritable(); \
            return;                                            \
        }                                                      \
    } while (false)

#define CE_SKIP_IF_VIDEOS_KNOWN_FOLDER_IS_UNAVAILABLE()                 \
    do {                                                                \
        if (!::ce::test_support::VideosKnownFolderIsAvailable()) {      \
            ::ce::test_support::SkipIfVideosKnownFolderIsUnavailable(); \
            return;                                                     \
        }                                                               \
    } while (false)
