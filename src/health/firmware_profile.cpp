// PSCord - Ed25519-signed declarative firmware compatibility profiles.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "health/firmware_profile.hpp"

#include "core/save_file.hpp"
#include "health/crypto_verify.hpp"
#include "third_party/yyjson/yyjson.h"

#include <cstdlib>

namespace hui::health
{
namespace
{

bool parse_fw_key(const char *key, std::uint16_t *out)
{
    if (!key || key[0] != '0' || (key[1] != 'x' && key[1] != 'X'))
        return false;
    char *end = nullptr;
    const unsigned long v = std::strtoul(key + 2, &end, 16);
    if (!end || *end != '\0' || end == key + 2 || v > 0xfffful)
        return false;
    *out = static_cast<std::uint16_t>(v);
    return true;
}

bool parse_hex_u32(const char *str, std::uint32_t *out)
{
    if (!str || str[0] != '0' || (str[1] != 'x' && str[1] != 'X'))
        return false;
    char *end = nullptr;
    const unsigned long v = std::strtoul(str + 2, &end, 16);
    if (!end || *end != '\0' || end == str + 2 || v > 0xfffffffful)
        return false;
    *out = static_cast<std::uint32_t>(v);
    return true;
}

bool parse_hex_bytes(const char *str, std::vector<std::uint8_t> *out)
{
    if (!str)
        return true;
    const std::string_view sv(str);
    if (sv.empty())
        return true;
    if (sv.size() % 2 != 0)
        return false;
    out->resize(sv.size() / 2);
    return crypto::hex_decode(sv, out->data(), out->size());
}

bool valid_avcap_mode(const std::string &mode)
{
    return mode == "base" || mode == "delta_1340" || mode == "block_1360" || mode == "disabled";
}

FirmwareRule make_rule(std::uint16_t fw_hi, bool syscall_unlock, bool gamebase, bool screen_sdr,
                       const char *mode)
{
    FirmwareRule r;
    r.fw_hi = fw_hi;
    r.enable_syscall_unlock = syscall_unlock;
    r.enable_gamebase = gamebase;
    r.whole_screen_sdr = screen_sdr;
    r.avcap_mode = mode;
    return r;
}

} // namespace

ProfileBundle default_firmware_profile()
{
    ProfileBundle bundle;
    bundle.schema = 1;
    bundle.seq = 1;
    bundle.min_app_version = "01.000.037";
    bundle.rules.push_back(make_rule(0x1160, true, false, true, "base"));
    bundle.rules.push_back(make_rule(0x1300, true, false, true, "base"));
    bundle.rules.push_back(make_rule(0x1320, true, false, true, "base"));
    bundle.rules.push_back(make_rule(0x1340, true, false, true, "delta_1340"));
    bundle.rules.push_back(make_rule(0x1342, true, false, true, "delta_1340"));
    // 13.60 block offsets are guarded in stream_avcap.c by exact fw_hi + prologue check.
    bundle.rules.push_back(make_rule(0x1360, true, false, false, "block_1360"));
    return bundle;
}

ProfileVerifyResult load_signed_profile(std::string_view json, std::string_view sig_hex,
                                        const std::uint8_t pubkey[32], std::uint64_t min_seq,
                                        ProfileBundle *out)
{
    ProfileVerifyResult res;
    if (!out || json.empty() || sig_hex.empty())
    {
        res.error = "empty_profile_or_signature";
        return res;
    }
    if (!crypto::ed25519_verify_hex(pubkey, json, sig_hex))
    {
        res.error = "invalid_ed25519_signature";
        return res;
    }

    yyjson_doc *doc = yyjson_read(json.data(), json.size(), 0);
    if (!doc)
    {
        res.error = "invalid_json";
        return res;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root))
    {
        yyjson_doc_free(doc);
        res.error = "root_not_object";
        return res;
    }

    const int schema = static_cast<int>(yyjson_get_sint(yyjson_obj_get(root, "schema")));
    const std::uint64_t seq = yyjson_get_uint(yyjson_obj_get(root, "seq"));
    if (schema != 1 || seq == 0)
    {
        yyjson_doc_free(doc);
        res.error = "unsupported_schema_or_seq";
        return res;
    }
    if (seq < min_seq)
    {
        yyjson_doc_free(doc);
        res.error = "profile_seq_rollback";
        return res;
    }

    ProfileBundle parsed;
    parsed.schema = schema;
    parsed.seq = seq;
    const char *min_ver = yyjson_get_str(yyjson_obj_get(root, "min_app_version"));
    parsed.min_app_version = min_ver ? min_ver : "";

    yyjson_val *fws = yyjson_obj_get(root, "firmwares");
    if (!yyjson_is_obj(fws))
    {
        yyjson_doc_free(doc);
        res.error = "missing_firmwares";
        return res;
    }

    size_t idx = 0;
    size_t max = 0;
    yyjson_val *key = nullptr;
    yyjson_val *val = nullptr;
    yyjson_obj_foreach(fws, idx, max, key, val)
    {
        std::uint16_t fw_hi = 0;
        if (!yyjson_is_str(key) || !yyjson_is_obj(val) ||
            !parse_fw_key(yyjson_get_str(key), &fw_hi))
        {
            yyjson_doc_free(doc);
            res.error = "invalid_firmware_entry";
            return res;
        }
        FirmwareRule rule;
        rule.fw_hi = fw_hi;
        yyjson_val *b_sys = yyjson_obj_get(val, "enable_syscall_unlock");
        yyjson_val *b_gb = yyjson_obj_get(val, "enable_gamebase");
        yyjson_val *b_scr = yyjson_obj_get(val, "whole_screen_sdr");
        rule.enable_syscall_unlock = yyjson_is_bool(b_sys) && yyjson_get_bool(b_sys);
        rule.enable_gamebase = yyjson_is_bool(b_gb) && yyjson_get_bool(b_gb);
        rule.whole_screen_sdr = yyjson_is_bool(b_scr) && yyjson_get_bool(b_scr);
        const char *mode = yyjson_get_str(yyjson_obj_get(val, "avcap_mode"));
        rule.avcap_mode = mode ? mode : "disabled";
        if (!valid_avcap_mode(rule.avcap_mode))
        {
            yyjson_doc_free(doc);
            res.error = "invalid_avcap_mode";
            return res;
        }

        yyjson_val *mods = yyjson_obj_get(val, "avcap2_modules");
        if (yyjson_is_arr(mods))
        {
            size_t mi = 0;
            size_t mm = 0;
            yyjson_val *m = nullptr;
            yyjson_arr_foreach(mods, mi, mm, m)
            {
                if (!yyjson_is_obj(m))
                {
                    yyjson_doc_free(doc);
                    res.error = "invalid_avcap_module";
                    return res;
                }
                AvcapModuleRule mr;
                const char *pfx = yyjson_get_str(yyjson_obj_get(m, "sha256_prefix"));
                mr.sha256_prefix = pfx ? pfx : "";
                if (mr.sha256_prefix.size() < 8)
                {
                    yyjson_doc_free(doc);
                    res.error = "invalid_sha256_prefix";
                    return res;
                }
                const char *qo = yyjson_get_str(yyjson_obj_get(m, "query_buffers_off"));
                const char *so = yyjson_get_str(yyjson_obj_get(m, "stream_buffer_off"));
                if ((qo && !parse_hex_u32(qo, &mr.query_buffers_off)) ||
                    (so && !parse_hex_u32(so, &mr.stream_buffer_off)))
                {
                    yyjson_doc_free(doc);
                    res.error = "invalid_module_offset";
                    return res;
                }
                const char *qp = yyjson_get_str(yyjson_obj_get(m, "query_prologue_hex"));
                const char *sp = yyjson_get_str(yyjson_obj_get(m, "stream_prologue_hex"));
                if (!parse_hex_bytes(qp, &mr.query_prologue) ||
                    !parse_hex_bytes(sp, &mr.stream_prologue))
                {
                    yyjson_doc_free(doc);
                    res.error = "invalid_prologue_hex";
                    return res;
                }
                rule.avcap2_modules.push_back(std::move(mr));
            }
        }
        parsed.rules.push_back(std::move(rule));
    }

    yyjson_doc_free(doc);
    *out = std::move(parsed);
    res.ok = true;
    return res;
}

const FirmwareRule *find_firmware_rule(const ProfileBundle &bundle, std::uint16_t fw_hi)
{
    for (const FirmwareRule &r : bundle.rules)
    {
        if (r.fw_hi == fw_hi)
            return &r;
    }
    return nullptr;
}

FirmwareRule effective_firmware_rule(const ProfileBundle &bundle, std::uint16_t fw_hi)
{
    if (const FirmwareRule *found = find_firmware_rule(bundle, fw_hi))
        return *found;
    FirmwareRule safe;
    safe.fw_hi = fw_hi;
    safe.enable_syscall_unlock = false;
    safe.enable_gamebase = false;
    safe.whole_screen_sdr = false;
    safe.avcap_mode = "disabled";
    return safe;
}

bool save_cached_profile(const std::string &dir, std::string_view json, std::string_view sig_hex)
{
    if (!save::ensure_directory(dir))
        return false;
    return save::write_atomic(dir + "/fw-profiles.json", json).empty() &&
           save::write_atomic(dir + "/fw-profiles.json.sig", sig_hex).empty();
}

bool load_cached_profile(const std::string &dir, const std::uint8_t pubkey[32], ProfileBundle *out)
{
    std::string json;
    std::string sig;
    if (!save::read_file(dir + "/fw-profiles.json", &json, 512u << 10) ||
        !save::read_file(dir + "/fw-profiles.json.sig", &sig, 1024))
    {
        return false;
    }
    while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r' || sig.back() == ' '))
        sig.pop_back();
    return load_signed_profile(json, sig, pubkey, 1, out).ok;
}

} // namespace hui::health
