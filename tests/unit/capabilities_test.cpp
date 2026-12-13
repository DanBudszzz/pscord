// PSCord - Unit tests for CapabilityRegistry, sig_scan, and HealthService.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "core/boot_guard.hpp"
#include "core/save_file.hpp"
#include "health/capabilities.hpp"
#include "health/crypto_verify.hpp"
#include "health/health_service.hpp"
#include "health/sig_scan.h"

#include <dirent.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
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
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/pscord-cap-XXXXXX";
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

using hui::health::BootGuard;
using hui::health::CapabilityRegistry;
using hui::health::Feature;
using hui::health::FeatureState;
using hui::health::HealthService;

TEST(CapabilitiesTest, CircuitBreakerTripsResetsAndInvalidatesOnTupleChange)
{
    CapabilityRegistry caps;
    caps.reset_for_firmware(0x13600000u, "deadbeef01234567", 4);
    EXPECT_TRUE(caps.allowed(Feature::avcap_game));

    caps.record_failure(Feature::avcap_game, 1, "fail 1", 3);
    EXPECT_TRUE(caps.allowed(Feature::avcap_game));
    caps.record_failure(Feature::avcap_game, 2, "fail 2", 3);
    EXPECT_TRUE(caps.allowed(Feature::avcap_game));
    caps.record_failure(Feature::avcap_game, 3, "fail 3", 3);
    EXPECT_FALSE(caps.allowed(Feature::avcap_game));
    EXPECT_EQ(caps.status(Feature::avcap_game).state, FeatureState::tripped);
    EXPECT_EQ(caps.status(Feature::avcap_game).consecutive_failures, 3);

    caps.mark_degraded(Feature::avcap_screen, "game only");
    EXPECT_EQ(caps.status(Feature::avcap_screen).state, FeatureState::degraded);
    caps.mark_unsupported(Feature::gamebase_card, "disabled on 11.60+");
    EXPECT_FALSE(caps.allowed(Feature::gamebase_card));

    const std::string saved = caps.to_json();

    // Matching tuple restores cached states.
    CapabilityRegistry loaded;
    EXPECT_TRUE(loaded.load_json(saved, 0x13600000u, "deadbeef01234567", 4));
    EXPECT_EQ(loaded.status(Feature::avcap_game).state, FeatureState::tripped);
    EXPECT_EQ(loaded.status(Feature::avcap_screen).state, FeatureState::degraded);
    EXPECT_EQ(loaded.status(Feature::gamebase_card).state, FeatureState::unsupported);

    // Changing any part of (fw_raw, avcap_hash, profile_seq) invalidates the cache.
    CapabilityRegistry wrong_fw;
    EXPECT_FALSE(wrong_fw.load_json(saved, 0x13800000u, "deadbeef01234567", 4));
    CapabilityRegistry wrong_hash;
    EXPECT_FALSE(wrong_hash.load_json(saved, 0x13600000u, "1111222233334444", 4));
    CapabilityRegistry wrong_seq;
    EXPECT_FALSE(wrong_seq.load_json(saved, 0x13600000u, "deadbeef01234567", 5));

    // Resetting the breaker allows retries again without resetting fw/hash/seq.
    loaded.reset_all_breakers();
    EXPECT_TRUE(loaded.allowed(Feature::avcap_game));
    EXPECT_EQ(loaded.status(Feature::avcap_game).state, FeatureState::unknown);
    // Unsupported stays unsupported unless profile changes.
    EXPECT_EQ(loaded.status(Feature::gamebase_card).state, FeatureState::unsupported);
}

TEST(SigScanTest, UniqueMatchWildcardsAndAmbiguity)
{
    const std::uint8_t buf[16] = {
        0x90, 0x90, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57,
        0xc3, 0x90, 0x55, 0x48, 0x99, 0xe5, 0x00, 0x00,
    };
    const std::uint8_t unique_pat[4] = {0x55, 0x48, 0x89, 0xe5};
    EXPECT_EQ(hui_sig_find_unique(buf, sizeof(buf), unique_pat, nullptr, sizeof(unique_pat)), 2);

    // Mask wildcard matches twice (offset 2 and offset 10) -> must reject as ambiguous (-1).
    const std::uint8_t mask_wild[4] = {1, 1, 0, 1};
    EXPECT_EQ(hui_sig_find_unique(buf, sizeof(buf), unique_pat, mask_wild, sizeof(unique_pat)), -1);

    // Missing pattern returns -1.
    const std::uint8_t absent[3] = {0xaa, 0xbb, 0xcc};
    EXPECT_EQ(hui_sig_find_unique(buf, sizeof(buf), absent, nullptr, sizeof(absent)), -1);

    EXPECT_EQ(hui_sig_verify_at(buf, sizeof(buf), 2, unique_pat, nullptr, sizeof(unique_pat)), 1);
    EXPECT_EQ(hui_sig_verify_at(buf, sizeof(buf), 10, unique_pat, mask_wild, sizeof(unique_pat)),
              1);
    EXPECT_EQ(hui_sig_verify_at(buf, sizeof(buf), 14, unique_pat, nullptr, sizeof(unique_pat)), 0);

    char hex17[17] = {};
    hui_health_sha256_prefix("", 0, hex17);
    EXPECT_STREQ(hex17, "e3b0c44298fc1c14");
}

TEST(HealthServiceTest, SyncsDaemonCapsExportsRedactedReportAndHandlesRecoveryCallbacks)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const std::string data_root = dir.path + "/data";
    const std::string diag_root = dir.path + "/diag";

    BootGuard safe_guard(data_root);
    EXPECT_EQ(safe_guard.begin_boot("01.000.037", false), hui::health::BootAction::normal);
    EXPECT_EQ(safe_guard.begin_boot("01.000.037", false), hui::health::BootAction::enter_safe_mode);

    auto &svc = HealthService::instance();
    svc.configure(data_root, diag_root, &safe_guard);
    svc.local_caps().reset_for_firmware(0x13600000u, "fedcba9876543210", 7);
    svc.set_profile_seq(7);
    svc.set_remote_url("http://192.0.2.42:9192/");
    svc.set_daemon_up(true);
    svc.set_backup_state(true, "01.000.036");

    int restart_calls = 0;
    int rollback_calls = 0;
    int retry_calls = 0;
    svc.set_callbacks([&]() { ++restart_calls; },
                      [&](std::string *err)
                      {
                          ++rollback_calls;
                          if (err)
                              err->clear();
                          return true;
                      },
                      [&]() { ++retry_calls; });

    CapabilityRegistry daemon_caps;
    daemon_caps.reset_for_firmware(0x13600000u, "fedcba9876543210", 9);
    daemon_caps.record_success(Feature::syscall_filter, "unlocked");
    daemon_caps.record_failure(Feature::avcap_game, 42, "encoder busy", 1);
    daemon_caps.mark_degraded(Feature::avcap_screen, "game only");
    daemon_caps.mark_unsupported(Feature::gamebase_card, "phone remote active");
    svc.update_daemon_caps_json(daemon_caps.to_json());

    const auto snap = svc.snapshot();
    EXPECT_TRUE(snap.boot.safe_mode);
    EXPECT_TRUE(snap.daemon_up);
    EXPECT_EQ(snap.profile_seq, 9u);
    EXPECT_EQ(snap.features[static_cast<std::size_t>(Feature::syscall_filter)].state,
              FeatureState::available);
    EXPECT_EQ(snap.features[static_cast<std::size_t>(Feature::avcap_game)].state,
              FeatureState::tripped);
    EXPECT_EQ(snap.features[static_cast<std::size_t>(Feature::avcap_screen)].state,
              FeatureState::degraded);
    EXPECT_EQ(snap.features[static_cast<std::size_t>(Feature::gamebase_card)].state,
              FeatureState::unsupported);

    svc.retry_paused_features();
    EXPECT_EQ(retry_calls, 1);
    EXPECT_TRUE(svc.local_caps().allowed(Feature::avcap_game));

    std::string written;
    ASSERT_TRUE(svc.export_health_report(&written));
    std::string json;
    ASSERT_TRUE(hui::save::read_file(written, &json));
    EXPECT_NE(json.find("\"profile_seq\":7"), std::string::npos);
    EXPECT_EQ(json.find("token"), std::string::npos);
    EXPECT_EQ(json.find("session"), std::string::npos);

    svc.exit_safe_mode_and_restart();
    EXPECT_EQ(restart_calls, 1);
    EXPECT_FALSE(safe_guard.state().safe_mode);

    std::string rb_err;
    EXPECT_TRUE(svc.rollback_and_restart(&rb_err));
    EXPECT_EQ(rollback_calls, 1);
    EXPECT_EQ(restart_calls, 2);
}

} // namespace
