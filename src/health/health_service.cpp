// PSCord - Shared health, Safe Mode, and recovery coordinator for app UI and main.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "health/health_service.hpp"

#include "core/save_file.hpp"

namespace hui::health
{

HealthService &HealthService::instance()
{
    static HealthService service;
    return service;
}

void HealthService::configure(std::string data_root, std::string diag_root, BootGuard *guard)
{
    std::lock_guard<std::mutex> hold(lock_);
    data_root_ = std::move(data_root);
    diag_root_ = std::move(diag_root);
    boot_guard_ = guard;
}

void HealthService::set_callbacks(std::function<void()> on_restart,
                                  std::function<bool(std::string *)> on_rollback,
                                  std::function<void()> on_retry_daemon)
{
    std::lock_guard<std::mutex> hold(lock_);
    on_restart_ = std::move(on_restart);
    on_rollback_ = std::move(on_rollback);
    on_retry_daemon_ = std::move(on_retry_daemon);
}

void HealthService::set_remote_url(std::string url)
{
    std::lock_guard<std::mutex> hold(lock_);
    remote_url_ = std::move(url);
}

void HealthService::set_profile_seq(std::uint64_t seq)
{
    std::lock_guard<std::mutex> hold(lock_);
    profile_seq_ = seq;
}

void HealthService::set_daemon_up(bool up)
{
    std::lock_guard<std::mutex> hold(lock_);
    daemon_up_ = up;
    if (up)
        local_caps_.record_success(Feature::daemon_rpc);
}

void HealthService::set_backup_state(bool available, std::string previous_version)
{
    std::lock_guard<std::mutex> hold(lock_);
    backup_available_ = available;
    backup_version_ = std::move(previous_version);
}

void HealthService::update_daemon_caps_json(const std::string &json)
{
    if (json.empty())
        return;
    CapabilityRegistry parsed;
    if (!parsed.parse_snapshot_json(json))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    has_daemon_caps_ = true;
    const auto sync_feature = [&](Feature f)
    {
        const FeatureStatus st = parsed.status(f);
        switch (st.state)
        {
        case FeatureState::available:
            local_caps_.record_success(f, st.reason);
            break;
        case FeatureState::degraded:
            local_caps_.mark_degraded(f, st.reason);
            break;
        case FeatureState::tripped:
            local_caps_.record_failure(f, st.last_rc, st.reason, 1);
            break;
        case FeatureState::unsupported:
            local_caps_.mark_unsupported(f, st.reason);
            break;
        case FeatureState::unknown:
            break;
        }
    };
    const auto fw = parsed.firmware_raw();
    const auto hash = parsed.avcap_hash();
    const auto seq = parsed.profile_seq();
    const FeatureStatus daemon_st = local_caps_.status(Feature::daemon_rpc);
    local_caps_.reset_for_firmware(fw, hash, seq ? seq : profile_seq_);
    if (daemon_st.state == FeatureState::available)
        local_caps_.record_success(Feature::daemon_rpc, daemon_st.reason);
    sync_feature(Feature::syscall_filter);
    sync_feature(Feature::avcap_game);
    sync_feature(Feature::avcap_screen);
    sync_feature(Feature::bg_audio_pump);
    sync_feature(Feature::gamebase_card);
}

CapabilityRegistry &HealthService::local_caps()
{
    return local_caps_;
}

bool HealthService::safe_mode() const
{
    std::lock_guard<std::mutex> hold(lock_);
    return boot_guard_ && boot_guard_->state().safe_mode;
}

HealthOverview HealthService::snapshot() const
{
    std::lock_guard<std::mutex> hold(lock_);
    HealthOverview out;
    if (boot_guard_)
        out.boot = boot_guard_->state();
    out.fw_raw = local_caps_.firmware_raw();
    out.profile_seq =
        has_daemon_caps_ && local_caps_.profile_seq() ? local_caps_.profile_seq() : profile_seq_;
    out.avcap_hash = local_caps_.avcap_hash();
    out.remote_url = remote_url_;
    out.daemon_up = daemon_up_;
    out.backup_available = backup_available_;
    out.backup_version = backup_version_;
    out.last_export_path = last_export_path_;
    for (std::size_t i = 0; i < static_cast<std::size_t>(Feature::count); ++i)
        out.features[i] = local_caps_.status(static_cast<Feature>(i));
    return out;
}

std::string HealthService::build_redacted_report_json() const
{
    std::lock_guard<std::mutex> hold(lock_);
    const std::string boot_json = boot_guard_ ? boot_guard_->to_json() : "{}";
    const std::string caps_json = local_caps_.to_json();
    return "{\"schema\":1,\"profile_seq\":" + std::to_string(profile_seq_) +
           ",\"daemon_up\":" + (daemon_up_ ? "true" : "false") +
           ",\"backup_available\":" + (backup_available_ ? "true" : "false") +
           ",\"boot\":" + boot_json + ",\"capabilities\":" + caps_json + "}\n";
}

void HealthService::retry_paused_features()
{
    std::function<void()> retry_fn;
    {
        std::lock_guard<std::mutex> hold(lock_);
        local_caps_.reset_all_breakers();
        retry_fn = on_retry_daemon_;
    }
    if (retry_fn)
        retry_fn();
}

void HealthService::exit_safe_mode_and_restart()
{
    std::function<void()> restart_fn;
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (boot_guard_)
            boot_guard_->clear_safe_mode();
        restart_fn = on_restart_;
    }
    if (restart_fn)
        restart_fn();
}

bool HealthService::rollback_and_restart(std::string *error)
{
    std::function<bool(std::string *)> rollback_fn;
    std::function<void()> restart_fn;
    BootGuard *guard = nullptr;
    std::string target_bad;
    {
        std::lock_guard<std::mutex> hold(lock_);
        rollback_fn = on_rollback_;
        restart_fn = on_restart_;
        guard = boot_guard_;
        if (guard)
            target_bad = guard->state().running_version;
    }
    if (!rollback_fn)
    {
        if (error)
            *error = "rollback_unavailable";
        return false;
    }
    std::string err;
    if (!rollback_fn(&err))
    {
        if (error)
            *error = err;
        return false;
    }
    if (guard)
        guard->record_rollback_done(target_bad, "user_requested_rollback");
    if (restart_fn)
        restart_fn();
    return true;
}

bool HealthService::export_health_report(std::string *written_path)
{
    const std::string json = build_redacted_report_json();
    std::string data_root;
    std::string diag_root;
    {
        std::lock_guard<std::mutex> hold(lock_);
        data_root = data_root_;
        diag_root = diag_root_;
    }
    std::string chosen;
    if (!data_root.empty())
    {
        save::ensure_directory(data_root);
        const std::string p = data_root + "/health-report.json";
        if (save::write_atomic(p, json).empty())
            chosen = p;
    }
    if (!diag_root.empty())
    {
        save::ensure_directory(diag_root);
        const std::string p = diag_root + "/health-report.json";
        if (save::write_atomic(p, json).empty() && chosen.empty())
            chosen = p;
    }
    if (chosen.empty())
        return false;
    {
        std::lock_guard<std::mutex> hold(lock_);
        last_export_path_ = chosen;
    }
    if (written_path)
        *written_path = chosen;
    return true;
}

} // namespace hui::health
