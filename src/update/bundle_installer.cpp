// PSCord - Verified A/B OTA bundle installer and atomic rollback engine.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "update/bundle_installer.hpp"

#include "core/save_file.hpp"
#include "health/crypto_verify.hpp"
#include "third_party/yyjson/yyjson.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace update
{
namespace
{

constexpr const char *kNewSuffix = ".pscu-new";
constexpr const char *kPrevSuffix = ".pscu-prev";

struct BackupEntry
{
    std::string rel;
    bool had_prev = false;
};

template <typename T> bool read_le(std::FILE *file, T &value)
{
    unsigned char bytes[sizeof(T)];
    if (std::fread(bytes, 1, sizeof(T), file) != sizeof(T))
        return false;
    value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= T(bytes[i]) << (8 * i);
    return true;
}

bool make_parents(const std::string &path)
{
    for (std::size_t slash = path.find('/', 1); slash != std::string::npos;
         slash = path.find('/', slash + 1))
    {
        const std::string dir = path.substr(0, slash);
        if (mkdir(dir.c_str(), 0777) != 0 && errno != EEXIST)
            return false;
        chmod(dir.c_str(), 0777);
    }
    return true;
}

bool file_exists(const std::string &path)
{
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    return ::stat(path.c_str(), &st) == 0;
}

bool file_size_bytes(const std::string &path, std::size_t *out)
{
    struct stat st;
    std::memset(&st, 0, sizeof(st));
    if (::stat(path.c_str(), &st) != 0 || st.st_size < 0)
        return false;
    *out = static_cast<std::size_t>(st.st_size);
    return true;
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

std::string encode_backup_manifest(const std::string &previous_version,
                                   const std::string &target_version,
                                   const std::vector<BackupEntry> &entries)
{
    std::string out = "{\"previous_version\":\"" + json_escape(previous_version) +
                      "\",\"target_version\":\"" + json_escape(target_version) + "\",\"files\":[";
    for (std::size_t i = 0; i < entries.size(); ++i)
    {
        if (i > 0)
            out += ',';
        out += "{\"path\":\"" + json_escape(entries[i].rel) +
               "\",\"had_prev\":" + (entries[i].had_prev ? "true" : "false") + "}";
    }
    out += "]}";
    return out;
}

bool parse_backup_manifest(const std::string &manifest_path, std::string *previous_version,
                           std::string *target_version, std::vector<BackupEntry> *entries)
{
    std::string raw;
    if (!hui::save::read_file(manifest_path, &raw, 2u << 20))
        return false;
    yyjson_doc *doc = yyjson_read(raw.data(), raw.size(), 0);
    if (!doc)
        return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = yyjson_is_obj(root);
    if (ok)
    {
        yyjson_val *pv = yyjson_obj_get(root, "previous_version");
        yyjson_val *tv = yyjson_obj_get(root, "target_version");
        if (previous_version && yyjson_is_str(pv))
            *previous_version = yyjson_get_str(pv);
        if (target_version && yyjson_is_str(tv))
            *target_version = yyjson_get_str(tv);
        yyjson_val *files = yyjson_obj_get(root, "files");
        if (!yyjson_is_arr(files))
            ok = false;
        else
        {
            size_t idx = 0;
            size_t max = 0;
            yyjson_val *item = nullptr;
            yyjson_arr_foreach(files, idx, max, item)
            {
                yyjson_val *p = yyjson_obj_get(item, "path");
                yyjson_val *hp = yyjson_obj_get(item, "had_prev");
                if (!yyjson_is_str(p) || !yyjson_is_bool(hp))
                {
                    ok = false;
                    break;
                }
                const std::string rel = yyjson_get_str(p);
                if (!safe_relative_path(rel))
                {
                    ok = false;
                    break;
                }
                BackupEntry e;
                e.rel = rel;
                e.had_prev = yyjson_get_bool(hp);
                entries->push_back(std::move(e));
            }
        }
    }
    yyjson_doc_free(doc);
    return ok && !entries->empty();
}

bool is_elf_magic(const unsigned char magic[4])
{
    return magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
}

bool is_fself_magic(const unsigned char magic[4])
{
    return magic[0] == 0x4f && magic[1] == 0x15 && magic[2] == 0x3d && magic[3] == 0x1d;
}

} // namespace

std::string canonical_manifest_message(const std::string &version, const std::string &sha256_hex,
                                       std::size_t bundle_size)
{
    return version + "\n" + sha256_hex + "\n" + std::to_string(bundle_size);
}

bool safe_relative_path(const std::string &path)
{
    if (path.empty() || path[0] == '/' || path.find('\\') != std::string::npos)
        return false;
    std::size_t start = 0;
    while (start <= path.size())
    {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        start = end + 1;
    }
    return true;
}

bool validate_executable_header(const std::string &rel_path, const std::string &staged_path)
{
    const bool is_eboot = (rel_path == "eboot.bin");
    const bool is_payload_elf = (rel_path.rfind("payload/", 0) == 0 && rel_path.size() > 4 &&
                                 rel_path.compare(rel_path.size() - 4, 4, ".elf") == 0);
    if (!is_eboot && !is_payload_elf)
        return true;

    std::FILE *file = std::fopen(staged_path.c_str(), "rb");
    if (!file)
        return false;
    unsigned char magic[4] = {};
    const std::size_t got = std::fread(magic, 1, sizeof(magic), file);
    std::fclose(file);
    if (got != 4)
        return false;
    return is_eboot ? (is_elf_magic(magic) || is_fself_magic(magic)) : is_elf_magic(magic);
}

InstallResult install_bundle(const std::string &bundle_path, const std::string &install_root,
                             const InstallOptions &options)
{
    InstallResult result;
    if (install_root.empty())
    {
        result.error = "Could not write to the app folder.";
        return result;
    }

    std::size_t bundle_size = 0;
    if (!file_size_bytes(bundle_path, &bundle_size) || bundle_size < sizeof(kBundleMagic) + 4)
    {
        result.error = "Could not open the update file.";
        return result;
    }
    if (options.expected_sha256.size() != 64 ||
        hui::health::crypto::sha256_file(bundle_path) != options.expected_sha256)
    {
        result.error = "The downloaded update is corrupt.";
        return result;
    }
    if (options.require_signature || !options.expected_sig_hex.empty())
    {
        const std::string msg = canonical_manifest_message(options.target_version,
                                                           options.expected_sha256, bundle_size);
        if (!hui::health::crypto::ed25519_verify_hex(options.pubkey, msg, options.expected_sig_hex))
        {
            result.error = "Update signature verification failed.";
            return result;
        }
    }

    std::FILE *in = std::fopen(bundle_path.c_str(), "rb");
    if (!in)
    {
        result.error = "Could not open the update file.";
        return result;
    }
    char magic[sizeof(kBundleMagic)];
    std::uint32_t count = 0;
    bool ok = std::fread(magic, 1, sizeof(magic), in) == sizeof(magic) &&
              std::memcmp(magic, kBundleMagic, sizeof(magic)) == 0 && read_le(in, count) &&
              count > 0;

    std::vector<BackupEntry> entries;
    std::vector<char> buf(1u << 16);
    for (std::uint32_t i = 0; ok && i < count; ++i)
    {
        std::uint16_t path_len = 0;
        std::uint64_t size = 0;
        std::string rel;
        ok = read_le(in, path_len) && path_len > 0;
        if (ok)
        {
            rel.resize(path_len);
            ok = std::fread(rel.data(), 1, path_len, in) == path_len && safe_relative_path(rel) &&
                 read_le(in, size);
        }
        if (!ok)
            break;
        const std::string staged = install_root + "/" + rel + kNewSuffix;
        std::FILE *out = make_parents(staged) ? std::fopen(staged.c_str(), "wb") : nullptr;
        ok = out != nullptr;
        if (ok)
        {
            BackupEntry entry;
            entry.rel = rel;
            entry.had_prev = file_exists(install_root + "/" + rel);
            entries.push_back(std::move(entry));
        }
        while (ok && size > 0)
        {
            const std::size_t chunk =
                static_cast<std::size_t>(std::min<std::uint64_t>(size, buf.size()));
            ok = std::fread(buf.data(), 1, chunk, in) == chunk &&
                 std::fwrite(buf.data(), 1, chunk, out) == chunk;
            size -= chunk;
        }
        if (out)
            ok = std::fclose(out) == 0 && ok;
        if (ok && !validate_executable_header(rel, staged))
        {
            std::printf("[update] invalid executable header in %s\n", rel.c_str());
            ok = false;
        }
    }
    std::fclose(in);

    const auto cleanup_staged = [&]()
    {
        for (const BackupEntry &e : entries)
            std::remove((install_root + "/" + e.rel + kNewSuffix).c_str());
    };
    if (!ok)
    {
        cleanup_staged();
        result.error = "The update could not be installed.";
        return result;
    }

    // Write backup manifest before modifying any live file so a partial failure
    // or early crash always knows every .pscu-prev file to restore.
    const std::string manifest_path = install_root + "/" + kBackupManifestName;
    if (!hui::save::write_atomic(
             manifest_path,
             encode_backup_manifest(options.current_version, options.target_version, entries))
             .empty())
    {
        cleanup_staged();
        result.error = "Could not record rollback state.";
        return result;
    }

    std::size_t swapped = 0;
    bool swap_ok = true;
    for (const BackupEntry &e : entries)
    {
        const std::string live = install_root + "/" + e.rel;
        const std::string prev = live + kPrevSuffix;
        const std::string staged = live + kNewSuffix;
        if (e.had_prev)
        {
            std::remove(prev.c_str());
            if (std::rename(live.c_str(), prev.c_str()) != 0)
            {
                swap_ok = false;
                break;
            }
        }
        if (std::rename(staged.c_str(), live.c_str()) != 0)
        {
            if (e.had_prev)
                (void)std::rename(prev.c_str(), live.c_str());
            swap_ok = false;
            break;
        }
        if (options.chmod_executables)
            (void)chmod(live.c_str(), 0777);
        ++swapped;
    }

    if (!swap_ok)
    {
        for (std::size_t i = swapped; i > 0; --i)
        {
            const BackupEntry &e = entries[i - 1];
            const std::string live = install_root + "/" + e.rel;
            const std::string prev = live + kPrevSuffix;
            std::remove(live.c_str());
            if (e.had_prev)
            {
                (void)std::rename(prev.c_str(), live.c_str());
                if (options.chmod_executables)
                    (void)chmod(live.c_str(), 0777);
            }
        }
        cleanup_staged();
        std::remove(manifest_path.c_str());
        result.error = "The update could not be installed.";
        return result;
    }

    for (const BackupEntry &e : entries)
        result.installed_rel_paths.push_back(e.rel);
    result.ok = true;
    return result;
}

bool has_backup(const std::string &install_root, std::string *previous_version,
                std::string *target_version)
{
    if (install_root.empty())
        return false;
    std::vector<BackupEntry> entries;
    return parse_backup_manifest(install_root + "/" + kBackupManifestName, previous_version,
                                 target_version, &entries);
}

bool rollback_install(const std::string &install_root, std::string *error)
{
    const std::string manifest_path = install_root + "/" + kBackupManifestName;
    std::string prev_ver;
    std::string target_ver;
    std::vector<BackupEntry> entries;
    if (!parse_backup_manifest(manifest_path, &prev_ver, &target_ver, &entries))
    {
        if (error)
            *error = "missing_backup_manifest";
        return false;
    }
    bool ok = true;
    for (const BackupEntry &e : entries)
    {
        const std::string live = install_root + "/" + e.rel;
        const std::string prev = live + kPrevSuffix;
        if (e.had_prev)
        {
            if (!file_exists(prev))
            {
                ok = false;
                continue;
            }
            std::remove(live.c_str());
            if (std::rename(prev.c_str(), live.c_str()) != 0)
                ok = false;
            else
                (void)chmod(live.c_str(), 0777);
        }
        else
        {
            if (std::remove(live.c_str()) != 0 && errno != ENOENT)
                ok = false;
        }
    }
    if (ok)
        std::remove(manifest_path.c_str());
    else if (error)
        *error = "rollback_rename_failed";
    return ok;
}

void prune_backups(const std::string &install_root)
{
    if (install_root.empty())
        return;
    const std::string manifest_path = install_root + "/" + kBackupManifestName;
    std::vector<BackupEntry> entries;
    if (!parse_backup_manifest(manifest_path, nullptr, nullptr, &entries))
        return;
    for (const BackupEntry &e : entries)
        std::remove((install_root + "/" + e.rel + kPrevSuffix).c_str());
    std::remove(manifest_path.c_str());
}

} // namespace update
