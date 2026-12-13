// PSCord - Unit tests for Ed25519-signed firmware compatibility profiles.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "health/crypto_verify.hpp"
#include "health/firmware_profile.hpp"
#include "health/signing_key.hpp"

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
        std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/pscord-prof-XXXXXX";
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

constexpr std::uint8_t kTestPubKey[32] = {
    0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
    0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a,
};

constexpr const char *kSignedProfileJson =
    "{\"schema\":1,\"seq\":5,\"min_app_version\":\"01.000.037\",\"firmwares\":"
    "{\"0x1360\":{\"enable_syscall_unlock\":true,\"enable_gamebase\":false,"
    "\"whole_screen_sdr\":false,\"avcap_mode\":\"block_1360\","
    "\"avcap2_modules\":[{\"sha256_prefix\":\"abcdef0123456789\","
    "\"query_buffers_off\":\"0x1b90\",\"stream_buffer_off\":\"0x1dc0\","
    "\"query_prologue_hex\":\"554889e5\",\"stream_prologue_hex\":\"f30f1efa\"}]},"
    "\"0x1380\":{\"enable_syscall_unlock\":false,\"enable_gamebase\":false,"
    "\"whole_screen_sdr\":true,\"avcap_mode\":\"base\"}}}";

constexpr const char *kSignedProfileSig =
    "9244e36a4fe01615194d8b5b2479727e6099d59e7aaba46737ec057f7b3b13b8"
    "ea73edf047b77058d6b80533782ca1a4f3e7b56b5353d077dd2e3ee08c8b4f03";

TEST(FirmwareProfileTest, VerifiesValidProfileAndFailsClosedOnUnmappedFirmware)
{
    hui::health::ProfileBundle bundle;
    const auto res = hui::health::load_signed_profile(kSignedProfileJson, kSignedProfileSig,
                                                      kTestPubKey, 1, &bundle);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_EQ(bundle.schema, 1);
    EXPECT_EQ(bundle.seq, 5u);
    EXPECT_EQ(bundle.min_app_version, "01.000.037");

    const auto r1360 = hui::health::effective_firmware_rule(bundle, 0x1360);
    EXPECT_TRUE(r1360.enable_syscall_unlock);
    EXPECT_FALSE(r1360.enable_gamebase);
    EXPECT_FALSE(r1360.whole_screen_sdr);
    EXPECT_EQ(r1360.avcap_mode, "block_1360");
    ASSERT_EQ(r1360.avcap2_modules.size(), 1u);
    EXPECT_EQ(r1360.avcap2_modules[0].sha256_prefix, "abcdef0123456789");
    EXPECT_EQ(r1360.avcap2_modules[0].query_buffers_off, 0x1b90u);
    EXPECT_EQ(r1360.avcap2_modules[0].stream_buffer_off, 0x1dc0u);
    EXPECT_EQ(r1360.avcap2_modules[0].query_prologue,
              (std::vector<std::uint8_t>{0x55, 0x48, 0x89, 0xe5}));
    EXPECT_EQ(r1360.avcap2_modules[0].stream_prologue,
              (std::vector<std::uint8_t>{0xf3, 0x0f, 0x1e, 0xfa}));

    // Unmapped future firmware (e.g. 14.00) must fail closed.
    const auto r1400 = hui::health::effective_firmware_rule(bundle, 0x1400);
    EXPECT_FALSE(r1400.enable_syscall_unlock);
    EXPECT_FALSE(r1400.enable_gamebase);
    EXPECT_FALSE(r1400.whole_screen_sdr);
    EXPECT_EQ(r1400.avcap_mode, "disabled");
}

TEST(FirmwareProfileTest, RejectsTamperWrongKeyZeroKeyAndSequenceRollback)
{
    hui::health::ProfileBundle out;

    // 1. Tamper 1 character in the JSON payload.
    std::string tampered = kSignedProfileJson;
    const auto pos = tampered.find("\"seq\":5");
    ASSERT_NE(pos, std::string::npos);
    tampered[pos + 6] = '6';
    EXPECT_FALSE(
        hui::health::load_signed_profile(tampered, kSignedProfileSig, kTestPubKey, 1, &out).ok);

    // 2. Wrong public key.
    std::uint8_t other_pub[32] = {};
    for (std::size_t i = 0; i < 32; ++i)
        other_pub[i] = kTestPubKey[i];
    other_pub[0] ^= 0xff;
    EXPECT_FALSE(
        hui::health::load_signed_profile(kSignedProfileJson, kSignedProfileSig, other_pub, 1, &out)
            .ok);

    // 3. Unconfigured all-zero public key must always fail closed, and test signatures
    // must be rejected against the configured maintainer public key.
    constexpr std::uint8_t kZeroPubKey[32] = {};
    EXPECT_FALSE(hui::health::crypto::pubkey_is_configured(kZeroPubKey));
    EXPECT_FALSE(hui::health::load_signed_profile(kSignedProfileJson, kSignedProfileSig,
                                                  kZeroPubKey, 1, &out)
                     .ok);
    EXPECT_TRUE(hui::health::crypto::pubkey_is_configured(hui::health::kMaintainerEd25519PubKey));
    EXPECT_FALSE(hui::health::load_signed_profile(kSignedProfileJson, kSignedProfileSig,
                                                  hui::health::kMaintainerEd25519PubKey, 1, &out)
                     .ok);

    // 4. Anti-rollback: seq 5 < min_seq 6 must be rejected.
    const auto rb = hui::health::load_signed_profile(kSignedProfileJson, kSignedProfileSig,
                                                     kTestPubKey, 6, &out);
    EXPECT_FALSE(rb.ok);
    EXPECT_EQ(rb.error, "profile_seq_rollback");
}

TEST(FirmwareProfileTest, SaveAndLoadCachedProfileRoundTripsAndDetectsTamper)
{
    TempDir dir;
    ASSERT_FALSE(dir.path.empty());

    ASSERT_TRUE(hui::health::save_cached_profile(dir.path, kSignedProfileJson, kSignedProfileSig));
    hui::health::ProfileBundle loaded;
    ASSERT_TRUE(hui::health::load_cached_profile(dir.path, kTestPubKey, &loaded));
    EXPECT_EQ(loaded.seq, 5u);

    // Tampered cache file fails signature verification on load.
    std::FILE *fp = std::fopen((dir.path + "/fw-profiles.json").c_str(), "ab");
    ASSERT_NE(fp, nullptr);
    std::fwrite(" ", 1, 1, fp);
    std::fclose(fp);
    EXPECT_FALSE(hui::health::load_cached_profile(dir.path, kTestPubKey, &loaded));
}

} // namespace
