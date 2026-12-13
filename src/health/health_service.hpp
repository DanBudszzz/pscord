// PSCord - Shared health, Safe Mode, and recovery coordinator for app UI and main.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "core/boot_guard.hpp"
#include "health/capabilities.hpp"
#include "health/firmware_profile.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace hui::health
{

struct HealthOverview
{
    BootState boot;
    std::uint32_t fw_raw = 0;
    std::uint64_t profile_seq = 0;
    std::string avcap_hash;
    std::string remote_url;
    bool daemon_up = false;
    bool backup_available = false;
    std::string backup_version;
    std::string last_export_path;
    std::array<FeatureStatus, static_cast<std::size_t>(Feature::count)> features{};
};

class HealthService
{
  public:
    static HealthService &instance();

    void configure(std::string data_root, std::string diag_root, BootGuard *guard);

    void set_callbacks(std::function<void()> on_restart,
                       std::function<bool(std::string *)> on_rollback,
                       std::function<void()> on_retry_daemon);

    void set_remote_url(std::string url);
    void set_profile_seq(std::uint64_t seq);
    void set_daemon_up(bool up);
    void set_backup_state(bool available, std::string previous_version);
    void update_daemon_caps_json(const std::string &json);

    CapabilityRegistry &local_caps();
    bool safe_mode() const;
    HealthOverview snapshot() const;
    std::string build_redacted_report_json() const;

    // UI-triggered recovery actions (thread-safe, no exceptions).
    void retry_paused_features();
    void exit_safe_mode_and_restart();
    bool rollback_and_restart(std::string *error);
    bool export_health_report(std::string *written_path);

  private:
    HealthService() = default;

    mutable std::mutex lock_;
    std::string data_root_;
    std::string diag_root_;
    BootGuard *boot_guard_ = nullptr;
    CapabilityRegistry local_caps_;
    bool has_daemon_caps_ = false;
    std::uint64_t profile_seq_ = 1;
    std::string remote_url_;
    bool daemon_up_ = false;
    bool backup_available_ = false;
    std::string backup_version_;
    std::string last_export_path_;
    std::function<void()> on_restart_;
    std::function<bool(std::string *)> on_rollback_;
    std::function<void()> on_retry_daemon_;
};

} // namespace hui::health
