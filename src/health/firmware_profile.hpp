// PSCord - Ed25519-signed declarative firmware compatibility profiles.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hui::health
{

struct AvcapModuleRule
{
    std::string sha256_prefix;
    std::uint32_t query_buffers_off = 0;
    std::uint32_t stream_buffer_off = 0;
    std::vector<std::uint8_t> query_prologue;
    std::vector<std::uint8_t> stream_prologue;
};

struct FirmwareRule
{
    std::uint16_t fw_hi = 0;
    bool enable_syscall_unlock = false;
    bool enable_gamebase = false;
    bool whole_screen_sdr = false;
    // "base", "delta_1340", "block_1360", or "disabled"
    std::string avcap_mode = "disabled";
    std::vector<AvcapModuleRule> avcap2_modules;
};

struct ProfileBundle
{
    int schema = 1;
    std::uint64_t seq = 0;
    std::string min_app_version;
    std::vector<FirmwareRule> rules;
};

struct ProfileVerifyResult
{
    bool ok = false;
    std::string error;
};

ProfileBundle default_firmware_profile();

// Strictly verifies the detached Ed25519 signature over raw JSON bytes, enforces
// schema == 1 and seq >= min_seq (anti-rollback), and parses all firmware rules.
ProfileVerifyResult load_signed_profile(std::string_view json, std::string_view sig_hex,
                                        const std::uint8_t pubkey[32], std::uint64_t min_seq,
                                        ProfileBundle *out);

// Returns exact rule if defined; otherwise nullptr.
const FirmwareRule *find_firmware_rule(const ProfileBundle &bundle, std::uint16_t fw_hi);

// Always returns a safe rule: exact match when present, or a fail-closed rule
// ("disabled", all privileged hooks false) when the firmware is unmapped.
FirmwareRule effective_firmware_rule(const ProfileBundle &bundle, std::uint16_t fw_hi);

bool save_cached_profile(const std::string &dir, std::string_view json, std::string_view sig_hex);
bool load_cached_profile(const std::string &dir, const std::uint8_t pubkey[32], ProfileBundle *out);

} // namespace hui::health
