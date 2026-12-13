// PSCord - Persistent boot-attempt counter, Safe Mode gate, and update rollback state.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "core/boot_guard.hpp"

#include "core/save_file.hpp"
#include "third_party/yyjson/yyjson.h"

#include <algorithm>
#include <cstdio>

namespace hui::health
{
namespace
{

constexpr int kCrashThreshold = 2;

std::string json_escape(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char raw : text)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
            {
                out.push_back(raw);
            }
            break;
        }
    }
    return out;
}

std::string read_str(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return yyjson_is_str(v) ? std::string(yyjson_get_str(v)) : std::string{};
}

} // namespace

BootGuard::BootGuard(std::string data_root) : path_(std::move(data_root) + "/boot_state.json")
{
    load();
}

void BootGuard::load()
{
    state_ = BootState{};
    std::string raw;
    if (!save::read_file(path_, &raw, 256u << 10))
        return;
    yyjson_doc *doc = yyjson_read(raw.data(), raw.size(), 0);
    if (!doc)
        return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (yyjson_is_obj(root))
    {
        yyjson_val *attempts = yyjson_obj_get(root, "boot_attempts");
        if (yyjson_is_int(attempts))
            state_.boot_attempts = std::max(0, static_cast<int>(yyjson_get_sint(attempts)));
        yyjson_val *sm = yyjson_obj_get(root, "safe_mode");
        if (yyjson_is_bool(sm))
            state_.safe_mode = yyjson_get_bool(sm);
        state_.running_version = read_str(root, "running_version");
        state_.last_healthy_version = read_str(root, "last_healthy_version");
        state_.pending_update_version = read_str(root, "pending_update_version");
        state_.rollback_source_version = read_str(root, "rollback_source_version");
        state_.last_rollback_reason = read_str(root, "last_rollback_reason");
        yyjson_val *bl = yyjson_obj_get(root, "blocklisted_versions");
        if (yyjson_is_arr(bl))
        {
            size_t idx = 0;
            size_t max = 0;
            yyjson_val *item = nullptr;
            yyjson_arr_foreach(bl, idx, max, item)
            {
                if (yyjson_is_str(item))
                {
                    const std::string ver = yyjson_get_str(item);
                    if (!ver.empty() && !is_blocklisted(ver))
                        state_.blocklisted_versions.push_back(ver);
                }
            }
        }
    }
    yyjson_doc_free(doc);
}

void BootGuard::save() const
{
    const auto slash = path_.rfind('/');
    if (slash != std::string::npos)
        save::ensure_directory(path_.substr(0, slash));
    (void)save::write_atomic(path_, to_json());
}

BootAction BootGuard::begin_boot(const std::string &current_version, bool has_prev_backup)
{
    // If :9192 (or the user externally) rolled back an unconfirmed update while
    // the app was closed, detect the restored version on launch and blocklist
    // the pending update version so OTA does not immediately reinstall it.
    if (!state_.pending_update_version.empty() && !state_.rollback_source_version.empty() &&
        current_version == state_.rollback_source_version &&
        current_version != state_.pending_update_version && !has_prev_backup)
    {
        record_rollback_done(state_.pending_update_version, "external_rollback_detected");
        state_.running_version = current_version;
        state_.boot_attempts = 1;
        save();
        return BootAction::normal;
    }

    state_.running_version = current_version;
    if (state_.safe_mode)
    {
        save();
        return BootAction::enter_safe_mode;
    }

    state_.boot_attempts += 1;
    if (!state_.pending_update_version.empty() && state_.boot_attempts >= kCrashThreshold &&
        has_prev_backup)
    {
        save();
        return BootAction::rollback_pending_update;
    }
    if (state_.boot_attempts >= kCrashThreshold)
    {
        state_.safe_mode = true;
        save();
        return BootAction::enter_safe_mode;
    }

    save();
    return BootAction::normal;
}

void BootGuard::mark_healthy(const std::string &current_version)
{
    // Safe Mode stays sticky until the user explicitly chooses to exit it,
    // preventing an immediate crash loop on the next launch.
    if (state_.safe_mode)
        return;
    state_.boot_attempts = 0;
    state_.running_version = current_version;
    state_.last_healthy_version = current_version;
    state_.pending_update_version.clear();
    state_.rollback_source_version.clear();
    save();
}

void BootGuard::record_pending_update(const std::string &target_version,
                                      const std::string &previous_version)
{
    state_.pending_update_version = target_version;
    state_.rollback_source_version = previous_version;
    state_.boot_attempts = 0;
    state_.safe_mode = false;
    save();
}

void BootGuard::record_rollback_done(const std::string &bad_version, const std::string &reason)
{
    if (!bad_version.empty() && !is_blocklisted(bad_version))
        state_.blocklisted_versions.push_back(bad_version);
    state_.pending_update_version.clear();
    state_.rollback_source_version.clear();
    state_.boot_attempts = 0;
    state_.safe_mode = false;
    state_.last_rollback_reason = reason;
    save();
}

void BootGuard::clear_safe_mode()
{
    state_.safe_mode = false;
    state_.boot_attempts = 0;
    save();
}

bool BootGuard::is_blocklisted(const std::string &version) const
{
    if (version.empty())
        return false;
    return std::find(state_.blocklisted_versions.begin(), state_.blocklisted_versions.end(),
                     version) != state_.blocklisted_versions.end();
}

const BootState &BootGuard::state() const
{
    return state_;
}

std::string BootGuard::to_json() const
{
    std::string out = "{\"boot_attempts\":";
    out += std::to_string(state_.boot_attempts);
    out += ",\"safe_mode\":";
    out += state_.safe_mode ? "true" : "false";
    out += ",\"running_version\":\"" + json_escape(state_.running_version) + "\"";
    out += ",\"last_healthy_version\":\"" + json_escape(state_.last_healthy_version) + "\"";
    out += ",\"pending_update_version\":\"" + json_escape(state_.pending_update_version) + "\"";
    out += ",\"rollback_source_version\":\"" + json_escape(state_.rollback_source_version) + "\"";
    out += ",\"last_rollback_reason\":\"" + json_escape(state_.last_rollback_reason) + "\"";
    out += ",\"blocklisted_versions\":[";
    for (std::size_t i = 0; i < state_.blocklisted_versions.size(); ++i)
    {
        if (i > 0)
            out += ',';
        out += "\"" + json_escape(state_.blocklisted_versions[i]) + "\"";
    }
    out += "]}";
    return out;
}

} // namespace hui::health
