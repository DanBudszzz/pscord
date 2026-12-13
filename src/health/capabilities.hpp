// PSCord - Per-firmware capability cache and subsystem circuit breakers.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace hui::health
{

enum class Feature
{
    daemon_rpc = 0,
    syscall_filter,
    avcap_game,
    avcap_screen,
    bg_audio_pump,
    gamebase_card,
    count
};

enum class FeatureState
{
    unknown = 0,
    available,
    degraded,
    tripped,
    unsupported
};

struct FeatureStatus
{
    FeatureState state = FeatureState::unknown;
    int consecutive_failures = 0;
    std::uint32_t last_rc = 0;
    std::string reason;
};

const char *feature_name(Feature f);
const char *feature_label(Feature f);
const char *state_name(FeatureState s);

class CapabilityRegistry
{
  public:
    void reset_for_firmware(std::uint32_t fw_raw, const std::string &avcap_hash,
                            std::uint64_t profile_seq);

    bool allowed(Feature f) const;
    void record_success(Feature f, const std::string &note = {});
    void record_failure(Feature f, std::uint32_t rc, const std::string &reason,
                        int trip_threshold = 3);
    void mark_unsupported(Feature f, const std::string &reason);
    void mark_degraded(Feature f, const std::string &reason);
    void reset_breaker(Feature f);
    void reset_all_breakers();

    FeatureStatus status(Feature f) const;
    std::uint32_t firmware_raw() const;
    std::string avcap_hash() const;
    std::uint64_t profile_seq() const;

    std::string to_json() const;
    // Loads cached states only if firmware_raw, avcap_hash, and profile_seq match.
    bool load_json(const std::string &json, std::uint32_t expected_fw,
                   const std::string &expected_avcap_hash, std::uint64_t expected_profile_seq);
    // Parses an unvalidated status JSON snapshot (e.g., returned by daemon CAPS).
    bool parse_snapshot_json(const std::string &json);

  private:
    mutable std::mutex lock_;
    std::uint32_t fw_raw_ = 0;
    std::string avcap_hash_;
    std::uint64_t profile_seq_ = 0;
    std::array<FeatureStatus, static_cast<std::size_t>(Feature::count)> features_{};
};

} // namespace hui::health
