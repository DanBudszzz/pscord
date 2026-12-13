// PSCord - Unit tests for A/B OTA bundle verification, backup swap, and rollback.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "core/save_file.hpp"
#include "health/crypto_verify.hpp"
#include "update/bundle_installer.hpp"

#include <dirent.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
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
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/pscord-upd-XXXXXX";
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

// RFC 8032 section 7.1 test vector #1 public key.
constexpr std::uint8_t kTestPubKey[32] = {
    0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
    0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a,
};

constexpr const char *kSignedV2Sha =
    "0c2bdf5414fe99c2a62b01b59657f3d6e542a2be86bea4d8c9ad06c35310020d";
constexpr std::size_t kSignedV2Size = 121;
constexpr const char *kSignedV2Sig =
    "80eca550e71388971049e4c5833d94f40572b1be20d429fd89c5a6d36051d762"
    "8ee8dea12500b05672a5320198fe0c2d21acced3206ad069267dd880327ef207";

std::string build_bundle(const std::vector<std::pair<std::string, std::string>> &files)
{
    std::string out(update::kBundleMagic, sizeof(update::kBundleMagic));
    const std::uint32_t count = static_cast<std::uint32_t>(files.size());
    for (int b = 0; b < 4; ++b)
        out.push_back(static_cast<char>((count >> (8 * b)) & 0xff));
    for (const auto &entry : files)
    {
        const std::uint16_t plen = static_cast<std::uint16_t>(entry.first.size());
        out.push_back(static_cast<char>(plen & 0xff));
        out.push_back(static_cast<char>((plen >> 8) & 0xff));
        out += entry.first;
        const std::uint64_t size = entry.second.size();
        for (int b = 0; b < 8; ++b)
            out.push_back(static_cast<char>((size >> (8 * b)) & 0xff));
        out += entry.second;
    }
    return out;
}

bool file_exists(const std::string &path)
{
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    return ::stat(path.c_str(), &st) == 0;
}

TEST(UpdaterRollbackTest, PathTraversalAndExecutableMagicValidation)
{
    EXPECT_TRUE(update::safe_relative_path("eboot.bin"));
    EXPECT_TRUE(update::safe_relative_path("assets/note.txt"));
    EXPECT_TRUE(update::safe_relative_path("payload/bg-voice.elf"));
    EXPECT_FALSE(update::safe_relative_path(""));
    EXPECT_FALSE(update::safe_relative_path("/etc/passwd"));
    EXPECT_FALSE(update::safe_relative_path("../evil"));
    EXPECT_FALSE(update::safe_relative_path("a/../b"));
    EXPECT_FALSE(update::safe_relative_path("a\\b"));
    EXPECT_FALSE(update::safe_relative_path("a//b"));

    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    ASSERT_EQ(hui::save::write_atomic(dir.path + "/ok_fself", "\x4f\x15\x3d\x1dxyz"), "");
    ASSERT_EQ(hui::save::write_atomic(dir.path + "/ok_elf", "\x7f"
                                                            "ELFxyz"),
              "");
    ASSERT_EQ(hui::save::write_atomic(dir.path + "/bad_txt", "NOT_ELF"), "");

    EXPECT_TRUE(update::validate_executable_header("eboot.bin", dir.path + "/ok_fself"));
    EXPECT_TRUE(update::validate_executable_header("eboot.bin", dir.path + "/ok_elf"));
    EXPECT_FALSE(update::validate_executable_header("eboot.bin", dir.path + "/bad_txt"));
    EXPECT_TRUE(update::validate_executable_header("payload/bg-voice.elf", dir.path + "/ok_elf"));
    EXPECT_FALSE(
        update::validate_executable_header("payload/bg-voice.elf", dir.path + "/ok_fself"));
    EXPECT_TRUE(update::validate_executable_header("assets/note.txt", dir.path + "/bad_txt"));
}

TEST(UpdaterRollbackTest, SignedInstallCreatesBackupsAndRollsBackCleanly)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const std::string app_root = dir.path + "/app";
    ASSERT_TRUE(hui::save::ensure_directory(app_root));
    ASSERT_TRUE(hui::save::ensure_directory(app_root + "/payload"));

    const std::string v1_eboot = "\x7f"
                                 "ELF-v1-eboot";
    const std::string v1_payload = "\x7f"
                                   "ELF-v1-payload";
    ASSERT_EQ(hui::save::write_atomic(app_root + "/eboot.bin", v1_eboot), "");
    ASSERT_EQ(hui::save::write_atomic(app_root + "/payload/bg-voice.elf", v1_payload), "");

    const std::vector<std::pair<std::string, std::string>> v2_files = {
        {"assets/note.txt", "v2-asset"},
        {"payload/bg-voice.elf", std::string("\x7f") + "ELF-v2-payload"},
        {"eboot.bin", std::string("\x4f\x15\x3d\x1d") + "eboot-v2"},
    };
    const std::string bundle_bytes = build_bundle(v2_files);
    ASSERT_EQ(bundle_bytes.size(), kSignedV2Size);
    const std::string bundle_path = dir.path + "/update.bin";
    ASSERT_EQ(hui::save::write_atomic(bundle_path, bundle_bytes), "");
    ASSERT_EQ(hui::health::crypto::sha256_file(bundle_path), kSignedV2Sha);

    update::InstallOptions opts;
    opts.expected_sha256 = kSignedV2Sha;
    opts.expected_sig_hex = kSignedV2Sig;
    opts.current_version = "01.000.037";
    opts.target_version = "01.000.038";
    opts.pubkey = kTestPubKey;
    opts.require_signature = true;

    const auto res = update::install_bundle(bundle_path, app_root, opts);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_EQ(res.installed_rel_paths.size(), 3u);

    std::string prev_ver;
    std::string target_ver;
    EXPECT_TRUE(update::has_backup(app_root, &prev_ver, &target_ver));
    EXPECT_EQ(prev_ver, "01.000.037");
    EXPECT_EQ(target_ver, "01.000.038");

    std::string live_eboot;
    std::string live_asset;
    ASSERT_TRUE(hui::save::read_file(app_root + "/eboot.bin", &live_eboot));
    ASSERT_TRUE(hui::save::read_file(app_root + "/assets/note.txt", &live_asset));
    EXPECT_EQ(live_eboot, std::string("\x4f\x15\x3d\x1d") + "eboot-v2");
    EXPECT_EQ(live_asset, "v2-asset");

    std::string rb_err;
    ASSERT_TRUE(update::rollback_install(app_root, &rb_err)) << rb_err;
    EXPECT_FALSE(update::has_backup(app_root));

    std::string restored_eboot;
    std::string restored_payload;
    ASSERT_TRUE(hui::save::read_file(app_root + "/eboot.bin", &restored_eboot));
    ASSERT_TRUE(hui::save::read_file(app_root + "/payload/bg-voice.elf", &restored_payload));
    EXPECT_EQ(restored_eboot, v1_eboot);
    EXPECT_EQ(restored_payload, v1_payload);
    EXPECT_FALSE(file_exists(app_root + "/assets/note.txt"));
}

TEST(UpdaterRollbackTest, RejectsBadShaBadSignatureAndBadEbootWithoutModifyingLiveFiles)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const std::string app_root = dir.path + "/app";
    ASSERT_TRUE(hui::save::ensure_directory(app_root));
    const std::string v1_eboot = "\x7f"
                                 "ELF-v1-good";
    ASSERT_EQ(hui::save::write_atomic(app_root + "/eboot.bin", v1_eboot), "");

    const std::vector<std::pair<std::string, std::string>> v2_files = {
        {"assets/note.txt", "v2-asset"},
        {"payload/bg-voice.elf", std::string("\x7f") + "ELF-v2-payload"},
        {"eboot.bin", std::string("\x4f\x15\x3d\x1d") + "eboot-v2"},
    };
    const std::string bundle_path = dir.path + "/update.bin";
    ASSERT_EQ(hui::save::write_atomic(bundle_path, build_bundle(v2_files)), "");

    // 1. Bad SHA-256
    {
        update::InstallOptions opts;
        opts.expected_sha256 = std::string(64, '0');
        opts.target_version = "01.000.038";
        const auto res = update::install_bundle(bundle_path, app_root, opts);
        EXPECT_FALSE(res.ok);
    }

    // 2. Bad Ed25519 signature (flip 1 nibble)
    {
        update::InstallOptions opts;
        opts.expected_sha256 = kSignedV2Sha;
        opts.expected_sig_hex = kSignedV2Sig;
        opts.expected_sig_hex[0] = (opts.expected_sig_hex[0] == '8') ? '9' : '8';
        opts.current_version = "01.000.037";
        opts.target_version = "01.000.038";
        opts.pubkey = kTestPubKey;
        opts.require_signature = true;
        const auto res = update::install_bundle(bundle_path, app_root, opts);
        EXPECT_FALSE(res.ok);
    }

    // 3. Zeroed pubkey fails closed even with valid signature bytes
    {
        const std::uint8_t zero_pub[32] = {};
        update::InstallOptions opts;
        opts.expected_sha256 = kSignedV2Sha;
        opts.expected_sig_hex = kSignedV2Sig;
        opts.target_version = "01.000.038";
        opts.pubkey = zero_pub;
        opts.require_signature = true;
        const auto res = update::install_bundle(bundle_path, app_root, opts);
        EXPECT_FALSE(res.ok);
    }

    // 4. Non-ELF eboot.bin rejected cleanly (with matching SHA-256, unsigned transitional mode)
    {
        const std::string bad_bundle = dir.path + "/bad_eboot.bin";
        const std::string bytes = build_bundle({{"eboot.bin", "NOT_AN_ELF_FILE"}});
        ASSERT_EQ(hui::save::write_atomic(bad_bundle, bytes), "");
        update::InstallOptions opts;
        opts.expected_sha256 = hui::health::crypto::sha256_file(bad_bundle);
        opts.current_version = "01.000.037";
        opts.target_version = "01.000.038";
        opts.require_signature = false;
        const auto res = update::install_bundle(bad_bundle, app_root, opts);
        EXPECT_FALSE(res.ok);
    }

    std::string live_after;
    ASSERT_TRUE(hui::save::read_file(app_root + "/eboot.bin", &live_after));
    EXPECT_EQ(live_after, v1_eboot);
    EXPECT_FALSE(update::has_backup(app_root));
    EXPECT_FALSE(file_exists(app_root + "/eboot.bin.pscu-new"));
}

TEST(UpdaterRollbackTest, PruneBackupsDeletesPrevAndManifestLeavingLiveIntact)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());
    const std::string app_root = dir.path + "/app";
    ASSERT_TRUE(hui::save::ensure_directory(app_root));
    ASSERT_EQ(hui::save::write_atomic(app_root + "/eboot.bin", "\x7f"
                                                               "ELF-v1"),
              "");

    const std::string bundle_path = dir.path + "/v2.bin";
    const std::string v2_eboot = "\x7f"
                                 "ELF-v2";
    ASSERT_EQ(hui::save::write_atomic(bundle_path, build_bundle({{"eboot.bin", v2_eboot}})), "");

    update::InstallOptions opts;
    opts.expected_sha256 = hui::health::crypto::sha256_file(bundle_path);
    opts.current_version = "01.000.037";
    opts.target_version = "01.000.038";
    const auto res = update::install_bundle(bundle_path, app_root, opts);
    ASSERT_TRUE(res.ok) << res.error;
    ASSERT_TRUE(update::has_backup(app_root));

    update::prune_backups(app_root);
    EXPECT_FALSE(update::has_backup(app_root));
    EXPECT_FALSE(file_exists(app_root + "/eboot.bin.pscu-prev"));
    EXPECT_FALSE(file_exists(app_root + "/" + std::string(update::kBackupManifestName)));

    std::string live;
    ASSERT_TRUE(hui::save::read_file(app_root + "/eboot.bin", &live));
    EXPECT_EQ(live, v2_eboot);
}

} // namespace
