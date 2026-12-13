// PSCord - Per-firmware capability cache and subsystem circuit breakers.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "health/capabilities.hpp"

#include "third_party/yyjson/yyjson.h"

#include <cstdio>
#include <string_view>

namespace hui::health
{
namespace
{

std::size_t to_index(Feature f)
{
    return static_cast<std::size_t>(f);
}

bool valid_feature(Feature f)
{
    const auto idx = to_index(f);
    return idx < static_cast<std::size_t>(Feature::count);
}

FeatureState parse_state(const char *s)
{
    if (!s)
        return FeatureState::unknown;
    if (std::string_view(s) == "available")
        return FeatureState::available;
    if (std::string_view(s) == "degraded")
        return FeatureState::degraded;
    if (std::string_view(s) == "tripped")
        return FeatureState::tripped;
    if (std::string_view(s) == "unsupported")
        return FeatureState::unsupported;
    return FeatureState::unknown;
}

std::string json_escape(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 8);
    for (const char raw : text)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (c == '"' || c == '\\')
        {
            out.push_back('\\');
            out.push_back(raw);
        }
        else if (c < 0x20)
        {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        }
        else
        {
            out.push_back(raw);
        }
    }
    return out;
}

} // namespace

const char *feature_name(Feature f)
{
    switch (f)
    {
    case Feature::daemon_rpc:
        return "daemon_rpc";
    case Feature::syscall_filter:
        return "syscall_filter";
    case Feature::avcap_game:
        return "avcap_game";
    case Feature::avcap_screen:
        return "avcap_screen";
    case Feature::bg_audio_pump:
        return "bg_audio_pump";
    case Feature::gamebase_card:
        return "gamebase_card";
    case Feature::count:
        break;
    }
    return "unknown";
}

const char *feature_label(Feature f)
{
    switch (f)
    {
    case Feature::daemon_rpc:
        return "Background Daemon";
    case Feature::syscall_filter:
        return "Privilege Filter";
    case Feature::avcap_game:
        return "Go Live Capture";
    case Feature::avcap_screen:
        return "Whole Screen Tap";
    case Feature::bg_audio_pump:
        return "Background Call Audio";
    case Feature::gamebase_card:
        return "Game Base Card";
    case Feature::count:
        break;
    }
    return "Unknown";
}

const char *state_name(FeatureState s)
{
    switch (s)
    {
    case FeatureState::available:
        return "available";
    case FeatureState::degraded:
        return "degraded";
    case FeatureState::tripped:
        return "tripped";
    case FeatureState::unsupported:
        return "unsupported";
    case FeatureState::unknown:
        break;
    }
    return "unknown";
}

void CapabilityRegistry::reset_for_firmware(std::uint32_t fw_raw, const std::string &avcap_hash,
                                            std::uint64_t profile_seq)
{
    std::lock_guard<std::mutex> hold(lock_);
    fw_raw_ = fw_raw;
    avcap_hash_ = avcap_hash;
    profile_seq_ = profile_seq;
    for (auto &st : features_)
        st = FeatureStatus{};
}

bool CapabilityRegistry::allowed(Feature f) const
{
    if (!valid_feature(f))
        return false;
    std::lock_guard<std::mutex> hold(lock_);
    const FeatureState s = features_[to_index(f)].state;
    return s != FeatureState::tripped && s != FeatureState::unsupported;
}

void CapabilityRegistry::record_success(Feature f, const std::string &note)
{
    if (!valid_feature(f))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    FeatureStatus &st = features_[to_index(f)];
    st.state = FeatureState::available;
    st.consecutive_failures = 0;
    st.last_rc = 0;
    st.reason = note;
}

void CapabilityRegistry::record_failure(Feature f, std::uint32_t rc, const std::string &reason,
                                        int trip_threshold)
{
    if (!valid_feature(f))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    FeatureStatus &st = features_[to_index(f)];
    if (st.state == FeatureState::unsupported)
        return;
    st.consecutive_failures += 1;
    st.last_rc = rc;
    st.reason = reason;
    if (trip_threshold <= 1 || st.consecutive_failures >= trip_threshold)
        st.state = FeatureState::tripped;
}

void CapabilityRegistry::mark_unsupported(Feature f, const std::string &reason)
{
    if (!valid_feature(f))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    FeatureStatus &st = features_[to_index(f)];
    st.state = FeatureState::unsupported;
    st.reason = reason;
}

void CapabilityRegistry::mark_degraded(Feature f, const std::string &reason)
{
    if (!valid_feature(f))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    FeatureStatus &st = features_[to_index(f)];
    st.state = FeatureState::degraded;
    st.reason = reason;
}

void CapabilityRegistry::reset_breaker(Feature f)
{
    if (!valid_feature(f))
        return;
    std::lock_guard<std::mutex> hold(lock_);
    FeatureStatus &st = features_[to_index(f)];
    if (st.state == FeatureState::tripped || st.state == FeatureState::degraded)
    {
        st.state = FeatureState::unknown;
        st.consecutive_failures = 0;
        st.last_rc = 0;
        st.reason.clear();
    }
}

void CapabilityRegistry::reset_all_breakers()
{
    std::lock_guard<std::mutex> hold(lock_);
    for (auto &st : features_)
    {
        if (st.state == FeatureState::tripped)
        {
            st.state = FeatureState::unknown;
            st.consecutive_failures = 0;
            st.last_rc = 0;
            st.reason.clear();
        }
    }
}

FeatureStatus CapabilityRegistry::status(Feature f) const
{
    if (!valid_feature(f))
        return {};
    std::lock_guard<std::mutex> hold(lock_);
    return features_[to_index(f)];
}

std::uint32_t CapabilityRegistry::firmware_raw() const
{
    std::lock_guard<std::mutex> hold(lock_);
    return fw_raw_;
}

std::string CapabilityRegistry::avcap_hash() const
{
    std::lock_guard<std::mutex> hold(lock_);
    return avcap_hash_;
}

std::uint64_t CapabilityRegistry::profile_seq() const
{
    std::lock_guard<std::mutex> hold(lock_);
    return profile_seq_;
}

std::string CapabilityRegistry::to_json() const
{
    std::lock_guard<std::mutex> hold(lock_);
    char fw_buf[24];
    std::snprintf(fw_buf, sizeof(fw_buf), "0x%08x", fw_raw_);
    std::string out = std::string("{\"fw\":\"") + fw_buf +
                      "\",\"fw_raw\":" + std::to_string(fw_raw_) + ",\"avcap_hash\":\"" +
                      json_escape(avcap_hash_) +
                      "\",\"profile_seq\":" + std::to_string(profile_seq_) + ",\"features\":{";
    for (std::size_t i = 0; i < static_cast<std::size_t>(Feature::count); ++i)
    {
        if (i > 0)
            out += ',';
        const Feature f = static_cast<Feature>(i);
        const FeatureStatus &st = features_[i];
        out += std::string("\"") + feature_name(f) + "\":{\"state\":\"" + state_name(st.state) +
               "\",\"failures\":" + std::to_string(st.consecutive_failures) +
               ",\"last_rc\":" + std::to_string(st.last_rc) + ",\"reason\":\"" +
               json_escape(st.reason) + "\"}";
    }
    out += "}}";
    return out;
}

bool CapabilityRegistry::load_json(const std::string &json, std::uint32_t expected_fw,
                                   const std::string &expected_avcap_hash,
                                   std::uint64_t expected_profile_seq)
{
    yyjson_doc *doc = yyjson_read(json.data(), json.size(), 0);
    if (!doc)
        return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool loaded = false;
    if (yyjson_is_obj(root))
    {
        const std::uint32_t fw =
            static_cast<std::uint32_t>(yyjson_get_uint(yyjson_obj_get(root, "fw_raw")));
        yyjson_val *hval = yyjson_obj_get(root, "avcap_hash");
        const std::string hash = yyjson_is_str(hval) ? yyjson_get_str(hval) : "";
        const std::uint64_t seq = yyjson_get_uint(yyjson_obj_get(root, "profile_seq"));
        if (fw == expected_fw && hash == expected_avcap_hash && seq == expected_profile_seq)
        {
            yyjson_doc_free(doc);
            return parse_snapshot_json(json);
        }
    }
    yyjson_doc_free(doc);
    return loaded;
}

bool CapabilityRegistry::parse_snapshot_json(const std::string &json)
{
    yyjson_doc *doc = yyjson_read(json.data(), json.size(), 0);
    if (!doc)
        return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root))
    {
        yyjson_doc_free(doc);
        return false;
    }
    std::lock_guard<std::mutex> hold(lock_);
    fw_raw_ = static_cast<std::uint32_t>(yyjson_get_uint(yyjson_obj_get(root, "fw_raw")));
    yyjson_val *hval = yyjson_obj_get(root, "avcap_hash");
    avcap_hash_ = yyjson_is_str(hval) ? yyjson_get_str(hval) : "";
    profile_seq_ = yyjson_get_uint(yyjson_obj_get(root, "profile_seq"));
    yyjson_val *feats = yyjson_obj_get(root, "features");
    if (yyjson_is_obj(feats))
    {
        for (std::size_t i = 0; i < static_cast<std::size_t>(Feature::count); ++i)
        {
            const Feature f = static_cast<Feature>(i);
            yyjson_val *obj = yyjson_obj_get(feats, feature_name(f));
            if (!yyjson_is_obj(obj))
                continue;
            FeatureStatus &st = features_[i];
            st.state = parse_state(yyjson_get_str(yyjson_obj_get(obj, "state")));
            st.consecutive_failures =
                static_cast<int>(yyjson_get_sint(yyjson_obj_get(obj, "failures")));
            st.last_rc =
                static_cast<std::uint32_t>(yyjson_get_uint(yyjson_obj_get(obj, "last_rc")));
            const char *r = yyjson_get_str(yyjson_obj_get(obj, "reason"));
            st.reason = r ? r : "";
        }
    }
    yyjson_doc_free(doc);
    return true;
}

} // namespace hui::health
