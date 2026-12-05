// PSCord - Payload Manager autostart file-format tests.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "voice/autostart.hpp"

#include <string>

#include <gtest/gtest.h>

namespace
{

const std::string kEntry = "/data/pldmgr/bg-voice.elf";

} // namespace

TEST(AutostartText, FindsPlainAndSpacedEntries)
{
    EXPECT_TRUE(voice::bg::autostart::has_entry(kEntry + "\n", kEntry));
    EXPECT_TRUE(voice::bg::autostart::has_entry("other.elf\n!1500\n" + kEntry + "\n", kEntry));
    EXPECT_TRUE(voice::bg::autostart::has_entry("  " + kEntry + "  \r\n", kEntry));
    EXPECT_FALSE(voice::bg::autostart::has_entry("", kEntry));
    EXPECT_FALSE(voice::bg::autostart::has_entry(kEntry + ".bak\n", kEntry));
    EXPECT_FALSE(voice::bg::autostart::has_entry("/data/pldmgr/other-bg-voice.elf\n", kEntry));
    // A delay entry is a pause, not a prefixed path; pldmgr rejects this line.
    EXPECT_FALSE(voice::bg::autostart::has_entry("!1500 " + kEntry + "\n", kEntry));
}

TEST(AutostartText, AddsTheEntryOnce)
{
    EXPECT_EQ(voice::bg::autostart::add_entry("", kEntry), kEntry + "\n");
    EXPECT_EQ(voice::bg::autostart::add_entry("other.elf\n", kEntry),
              "other.elf\n" + kEntry + "\n");
    EXPECT_EQ(voice::bg::autostart::add_entry("other.elf", kEntry), "other.elf\n" + kEntry + "\n");

    const std::string present = "other.elf\n!900\n" + kEntry + "\n";
    EXPECT_EQ(voice::bg::autostart::add_entry(present, kEntry), present);
}

TEST(AutostartText, RemovesTheEntryAndKeepsTheRest)
{
    EXPECT_EQ(voice::bg::autostart::remove_entry(kEntry + "\n", kEntry), "");
    EXPECT_EQ(voice::bg::autostart::remove_entry("before.elf\n" + kEntry + "\nafter.elf\n", kEntry),
              "before.elf\nafter.elf\n");
    EXPECT_EQ(voice::bg::autostart::remove_entry("!300\n" + kEntry + "\nother.elf", kEntry),
              "!300\nother.elf");
    EXPECT_EQ(voice::bg::autostart::remove_entry("other.elf\n", kEntry), "other.elf\n");
}

TEST(AutostartText, ReadsConfigValues)
{
    const std::string config = "AUTOLOAD_ENABLED=0\r\nAUTOLOAD_DELAY=5\nAUTO_BROWSER_OPEN=1\n";
    EXPECT_EQ(voice::bg::autostart::config_get(config, "AUTOLOAD_ENABLED"), "0");
    EXPECT_EQ(voice::bg::autostart::config_get(config, "AUTOLOAD_DELAY"), "5");
    EXPECT_EQ(voice::bg::autostart::config_get(config, "MISSING"), "");
    EXPECT_EQ(voice::bg::autostart::config_get("NOT_AUTOLOAD_ENABLED=1\n", "AUTOLOAD_ENABLED"), "");
}

TEST(AutostartText, SetsConfigValuesAndKeepsUnknownLines)
{
    const std::string config =
        "# keep this comment\nAUTOLOAD_ENABLED=0\nLAST_REPOSITORY_UPDATE=42\n";
    EXPECT_EQ(voice::bg::autostart::config_set(config, "AUTOLOAD_ENABLED", "1"),
              "# keep this comment\nAUTOLOAD_ENABLED=1\nLAST_REPOSITORY_UPDATE=42\n");
    EXPECT_EQ(voice::bg::autostart::config_set("AUTOLOAD_ENABLED=0", "AUTOLOAD_ENABLED", "1"),
              "AUTOLOAD_ENABLED=1\n");
    EXPECT_EQ(voice::bg::autostart::config_set("", "AUTOLOAD_ENABLED", "1"),
              "AUTOLOAD_ENABLED=1\n");
    EXPECT_EQ(voice::bg::autostart::config_set("A=1\nB=2", "C", "3"), "A=1\nB=2\nC=3\n");
}

TEST(AutostartText, ConfigSetIsIdempotent)
{
    const std::string config = "AUTOLOAD_ENABLED=1\nAUTOLOAD_DELAY=5\n";
    EXPECT_EQ(voice::bg::autostart::config_set(config, "AUTOLOAD_ENABLED", "1"), config);
}

TEST(AutostartText, ConfigSetReplacesDuplicateKeys)
{
    const std::string config = "AUTOLOAD_ENABLED=0\nAUTOLOAD_ENABLED=1\n";
    EXPECT_EQ(voice::bg::autostart::config_set(config, "AUTOLOAD_ENABLED", "0"),
              "AUTOLOAD_ENABLED=0\nAUTOLOAD_ENABLED=0\n");
}
