// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The buffer contract of the API 2.3 JSON writers (ce_settings_describe and the writers beside it): a NULL buffer
// queries the size, a short buffer answers CE_E_BUFFER_TOO_SMALL with the size, and *needed counts the terminator.
#include "include/cengine/cengine.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

namespace {

// The document is valid UTF-8 JSON: the frontend's reader accepts it (brackets, no BOM, one trailing NUL).
TEST(SettingsDescribeContract, ANullBufferOnlyQueriesTheSize) {
    size_t needed = 0;
    EXPECT_EQ(CE_OK, ce_settings_describe(nullptr, 0, &needed));
    EXPECT_GT(needed, 1u);
}

TEST(SettingsDescribeContract, AShortBufferReportsTheSizeItNeeded) {
    size_t needed = 0;
    ASSERT_EQ(CE_OK, ce_settings_describe(nullptr, 0, &needed));
    std::string buffer(needed, '\0');
    size_t needed_again = 0;
    EXPECT_EQ(CE_E_BUFFER_TOO_SMALL, ce_settings_describe(buffer.data(), needed - 1, &needed_again));
    EXPECT_EQ(needed, needed_again);
}

TEST(SettingsDescribeContract, AnExactBufferReceivesTheDocumentAndItsTerminator) {
    size_t needed = 0;
    ASSERT_EQ(CE_OK, ce_settings_describe(nullptr, 0, &needed));
    std::string buffer(needed, '\x7f');
    EXPECT_EQ(CE_OK, ce_settings_describe(buffer.data(), needed, nullptr));
    EXPECT_EQ('\0', buffer[needed - 1]);
    EXPECT_EQ('[', buffer.front());
    EXPECT_EQ(']', buffer[needed - 2]);
}

// The schema is static, so two calls answer the same bytes: the page can cache the document.
TEST(SettingsDescribeContract, TwoCallsAgree) {
    size_t needed = 0;
    ASSERT_EQ(CE_OK, ce_settings_describe(nullptr, 0, &needed));
    std::string first(needed, '\0');
    std::string second(needed, '\0');
    ASSERT_EQ(CE_OK, ce_settings_describe(first.data(), first.size(), nullptr));
    ASSERT_EQ(CE_OK, ce_settings_describe(second.data(), second.size(), nullptr));
    EXPECT_EQ(first, second);
}

}  // namespace
