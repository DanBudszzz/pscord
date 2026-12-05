// PSCord - HBC v89 patcher tests for the Game Base action card.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "gamebase/hbc_patch.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{

constexpr std::uint64_t kHbcMagic = 0x1F1903C103BC1FC6ULL;

void put64(std::vector<std::uint8_t> &buf, std::size_t at, std::uint64_t value)
{
    for (int i = 0; i < 8; ++i)
    {
        buf[at + std::size_t(i)] = std::uint8_t((value >> (8 * i)) & 0xffu);
    }
}

void put32(std::vector<std::uint8_t> &buf, std::size_t at, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
    {
        buf[at + std::size_t(i)] = std::uint8_t((value >> (8 * i)) & 0xffu);
    }
}

// A structurally valid HBC v89 with no functions, strings or other sections.
// It is not NPXS40036, so the patcher must recognise it and decline.
std::vector<std::uint8_t> empty_hbc(std::uint32_t file_length = 148, std::uint32_t version = 89,
                                    std::size_t buffer_size = 148)
{
    std::vector<std::uint8_t> buf(buffer_size, 0);
    put64(buf, 0, kHbcMagic);
    put32(buf, 8, version);
    put32(buf, 32, file_length);
    return buf;
}

struct Result
{
    int rc = 0;
    std::vector<std::uint8_t> out;
    std::string error;
};

Result patch(const std::vector<std::uint8_t> &src)
{
    std::uint8_t *out = nullptr;
    std::size_t out_len = 0;
    char error[256] = {};
    Result result;
    result.rc = hbc_patch_voice_chat(src.data(), src.size(), &out, &out_len, error, sizeof(error));
    result.error = error;
    if (out)
    {
        result.out.assign(out, out + out_len);
        std::free(out);
    }
    return result;
}

} // namespace

TEST(HbcPatch, RejectsGarbageWithoutTouchingTheOutput)
{
    const std::vector<std::uint8_t> garbage(148, 0x41);
    std::uint8_t *out = reinterpret_cast<std::uint8_t *>(0x1);
    std::size_t out_len = 99;
    char error[64] = {};

    EXPECT_EQ(
        hbc_patch_voice_chat(garbage.data(), garbage.size(), &out, &out_len, error, sizeof(error)),
        -1);
    EXPECT_EQ(out, nullptr);
    EXPECT_EQ(out_len, 0u);
    EXPECT_NE(std::string(error).find("invalid HBC"), std::string::npos);
}

TEST(HbcPatch, RejectsShortBuffers)
{
    const std::vector<std::uint8_t> tiny(64, 0);
    EXPECT_EQ(patch(tiny).rc, -1);
}

TEST(HbcPatch, RejectsAnotherHbcVersion)
{
    EXPECT_EQ(patch(empty_hbc(148, 90)).rc, -1);
}

TEST(HbcPatch, RejectsAFileLengthPastTheBuffer)
{
    EXPECT_EQ(patch(empty_hbc(4096, 89, 148)).rc, -1);
}

TEST(HbcPatch, AcceptsValidHbcThatIsNotTheActionCards)
{
    const Result result = patch(empty_hbc());
    EXPECT_EQ(result.rc, 0);
    EXPECT_TRUE(result.out.empty());
    EXPECT_NE(result.error.find("rtc=0"), std::string::npos);
}

TEST(HbcPatch, RejectsASectionEndThatOverflowsTheFile)
{
    // One string table entry needs four bytes past the 128-byte header; the
    // declared file is only 148 bytes, so the footer would not fit.
    std::vector<std::uint8_t> src = empty_hbc();
    put32(src, 52, 1); // stringCount
    EXPECT_EQ(patch(src).rc, -1);
}
