// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <initializer_list>

#include "tt-umd-utils/error.hpp"
#include "tt-umd-utils/internal/host.hpp"

using namespace tt::umd;
namespace fs = std::filesystem;

// Each call hands out a distinct, empty directory directly under the system temp directory, private
// to the current user.
TEST(CreateUniqueTempDir, CreatesDistinctPrivateDirectories) {
    const fs::path a = utils::create_unique_temp_dir();
    const fs::path b = utils::create_unique_temp_dir();
    EXPECT_NE(a, b);
    for (const fs::path& dir : {a, b}) {
        EXPECT_TRUE(fs::equivalent(dir.parent_path(), fs::temp_directory_path()));
        EXPECT_TRUE(fs::is_directory(dir));
        EXPECT_TRUE(fs::is_empty(dir));
#ifndef _WIN32  // Windows has no POSIX permission bits.
        EXPECT_EQ(fs::status(dir).permissions(), fs::perms::owner_all);
#endif
    }
    fs::remove(a);
    fs::remove(b);
}

#ifndef _WIN32  // Windows reads the temp directory from TMP/TEMP and falls back silently.
// A filesystem failure surfaces as a UMD error, not a std::filesystem::filesystem_error.
TEST(CreateUniqueTempDir, ThrowsUmdErrorWhenTempDirIsMissing) {
    const auto saved_tmpdir = utils::get_env_var_value("TMPDIR");
    setenv("TMPDIR", "/nonexistent/umd_test_tmpdir", 1);
    EXPECT_THROW(utils::create_unique_temp_dir(), error::UmdException<error::RuntimeError>);
    if (saved_tmpdir) {
        setenv("TMPDIR", saved_tmpdir->c_str(), 1);
    } else {
        unsetenv("TMPDIR");
    }
}
#endif
