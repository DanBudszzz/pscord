// PSCord - Unit tests for BootGuard crash counters, Safe Mode, and rollback state.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "core/boot_guard.hpp"
#include "core/save_file.hpp"

#include <dirent.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{

void remove_tree(const std::string &path)
{
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::lstat(path.c_str(), &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode))
    {
        ::unlink(path.c_str());
        return;
    }
    DIR *dir = ::opendir(path.c_str());
    if (dir)
    {
        while (const dirent *ent = ::readdir(dir))
        {
            const std::string name = ent->d_name;
            if (name == "." || name == "..")
                continue;
            remove_tree(path + "/" + name);
        }
        ::closedir(dir);
    }
    ::rmdir(path.c_str());
}

struct TempDir
{
    std::string path;

    TempDir()
    {
        const char *tmp = std::getenv("TMPDIR");
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/pscord-bg-XXXXXX";
        std::vector<char> buf(pattern.begin(), pattern.end());
        buf.push_back('\0');
        char *made = ::mkdtemp(buf.data());
        if (made)
            path = made;
    }

    ~TempDir()
    {
        if (!path.empty())
            remove_tree(path);
    }
};

using hui::health::BootAction;
using hui::health::BootGuard;

TEST(BootGuardTest, NormalBootMarksHealthyAndResetsAttempts)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    {
        BootGuard guard(dir.path);
        EXPECT_EQ(guard.begin_boot("01.000.037", false), BootAction::normal);
        EXPECT_EQ(guard.state().boot_attempts, 1);
        EXPECT_FALSE(guard.state().safe_mode);
        EXPECT_EQ(guard.state().running_version, "01.000.037");

        guard.mark_healthy("01.000.037");
        EXPECT_EQ(guard.state().boot_attempts, 0);
        EXPECT_EQ(guard.state().last_healthy_version, "01.000.037");
    }

    BootGuard reloaded(dir.path);
    EXPECT_EQ(reloaded.state().boot_attempts, 0);
    EXPECT_EQ(reloaded.state().last_healthy_version, "01.000.037");
    EXPECT_EQ(reloaded.begin_boot("01.000.037", false), BootAction::normal);
    EXPECT_EQ(reloaded.state().boot_attempts, 1);
}

TEST(BootGuardTest, TwoCrashBootsEnterStickySafeMode)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    // Boot 1 crashes before mark_healthy.
    {
        BootGuard g1(dir.path);
        EXPECT_EQ(g1.begin_boot("01.000.037", false), BootAction::normal);
        EXPECT_EQ(g1.state().boot_attempts, 1);
    }

    // Boot 2 reaches crash threshold -> enters Safe Mode.
    {
        BootGuard g2(dir.path);
        EXPECT_EQ(g2.begin_boot("01.000.037", false), BootAction::enter_safe_mode);
        EXPECT_TRUE(g2.state().safe_mode);
        // Stability timer must not clear Safe Mode automatically.
        g2.mark_healthy("01.000.037");
        EXPECT_TRUE(g2.state().safe_mode);
    }

    // Subsequent launch remains in Safe Mode until explicitly cleared.
    {
        BootGuard g3(dir.path);
        EXPECT_EQ(g3.begin_boot("01.000.037", false), BootAction::enter_safe_mode);
        EXPECT_TRUE(g3.state().safe_mode);

        g3.clear_safe_mode();
        EXPECT_FALSE(g3.state().safe_mode);
        EXPECT_EQ(g3.state().boot_attempts, 0);
    }

    BootGuard g4(dir.path);
    EXPECT_EQ(g4.begin_boot("01.000.037", false), BootAction::normal);
    EXPECT_FALSE(g4.state().safe_mode);
}

TEST(BootGuardTest, PendingUpdateCrashTriggersRollbackAndBlocklist)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    {
        BootGuard guard(dir.path);
        guard.record_pending_update("01.000.038", "01.000.037");
        EXPECT_EQ(guard.begin_boot("01.000.038", true), BootAction::normal);
    }

    {
        BootGuard guard(dir.path);
        EXPECT_EQ(guard.begin_boot("01.000.038", true), BootAction::rollback_pending_update);
        guard.record_rollback_done("01.000.038", "auto_rollback_crash_loop");
        EXPECT_TRUE(guard.is_blocklisted("01.000.038"));
        EXPECT_FALSE(guard.is_blocklisted("01.000.037"));
        EXPECT_FALSE(guard.is_blocklisted(""));
        EXPECT_TRUE(guard.state().pending_update_version.empty());
        EXPECT_FALSE(guard.state().safe_mode);
        EXPECT_EQ(guard.state().last_rollback_reason, "auto_rollback_crash_loop");
    }

    BootGuard reloaded(dir.path);
    EXPECT_TRUE(reloaded.is_blocklisted("01.000.038"));
    EXPECT_EQ(reloaded.begin_boot("01.000.037", false), BootAction::normal);
}

TEST(BootGuardTest, DetectsExternalRollbackAndBlocklistsPendingVersion)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    {
        BootGuard guard(dir.path);
        guard.record_pending_update("01.000.038", "01.000.037");
    }

    // Remote recovery (:9192) restored 01.000.037 and deleted .pscu-backup.json.
    BootGuard next(dir.path);
    EXPECT_EQ(next.begin_boot("01.000.037", false), BootAction::normal);
    EXPECT_TRUE(next.is_blocklisted("01.000.038"));
    EXPECT_TRUE(next.state().pending_update_version.empty());
    EXPECT_FALSE(next.state().safe_mode);
    EXPECT_EQ(next.state().last_rollback_reason, "external_rollback_detected");
}

TEST(BootGuardTest, RecoversFromCorruptJson)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    ASSERT_EQ(hui::save::write_atomic(dir.path + "/boot_state.json", "{not valid json!!"), "");
    BootGuard guard(dir.path);
    EXPECT_EQ(guard.begin_boot("01.000.037", false), BootAction::normal);
    EXPECT_EQ(guard.state().boot_attempts, 1);
    EXPECT_FALSE(guard.state().safe_mode);
}

} // namespace
