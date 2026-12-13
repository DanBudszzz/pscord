// PSCord - Persistent boot-attempt counter, Safe Mode gate, and update rollback state.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <string>
#include <vector>

namespace hui::health
{

struct BootState
{
    int boot_attempts = 0;
    bool safe_mode = false;
    std::string running_version;
    std::string last_healthy_version;
    std::string pending_update_version;
    std::string rollback_source_version;
    std::string last_rollback_reason;
    std::vector<std::string> blocklisted_versions;
};

enum class BootAction
{
    normal,
    enter_safe_mode,
    rollback_pending_update,
};

// Persisted in <data_root>/boot_state.json using atomic temp-file replacement.
class BootGuard
{
  public:
    explicit BootGuard(std::string data_root);

    // Increments boot_attempts immediately on entry before risky init begins.
    // Call mark_healthy() once the app has run cleanly past the stability window.
    BootAction begin_boot(const std::string &current_version, bool has_prev_backup);
    void mark_healthy(const std::string &current_version);

    void record_pending_update(const std::string &target_version,
                               const std::string &previous_version);
    void record_rollback_done(const std::string &bad_version, const std::string &reason);
    void clear_safe_mode();

    bool is_blocklisted(const std::string &version) const;
    const BootState &state() const;
    std::string to_json() const;

  private:
    void load();
    void save() const;

    std::string path_;
    BootState state_;
};

} // namespace hui::health
