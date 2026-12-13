// PSCord - Verified A/B OTA bundle installer and atomic rollback engine.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace update
{

// Bundle layout, little-endian: "PSCUPD1\n", u32 file count, then per file
// u16 path length, the path relative to the install folder, u64 size, bytes.
inline constexpr char kBundleMagic[8] = {'P', 'S', 'C', 'U', 'P', 'D', '1', '\n'};
inline constexpr const char *kBackupManifestName = ".pscu-backup.json";

struct InstallOptions
{
    std::string expected_sha256;
    std::string expected_sig_hex;
    std::string current_version;
    std::string target_version;
    const std::uint8_t *pubkey = nullptr;
    bool require_signature = false;
    bool chmod_executables = true;
};

struct InstallResult
{
    bool ok = false;
    std::string error;
    std::vector<std::string> installed_rel_paths;
};

// Canonical message signed by tools/make-update-bundle.py --signing-key:
// "<version>\n<sha256_hex>\n<bundle_bytes>"
std::string canonical_manifest_message(const std::string &version, const std::string &sha256_hex,
                                       std::size_t bundle_size);

// Validates bundle path-traversal safety and executable magic headers.
bool safe_relative_path(const std::string &path);
bool validate_executable_header(const std::string &rel_path, const std::string &staged_path);

// Verifies SHA-256 (+ Ed25519 when required or provided), stages .pscu-new files,
// backs up previous targets to .pscu-prev, and swaps atomically (unwinding on error).
InstallResult install_bundle(const std::string &bundle_path, const std::string &install_root,
                             const InstallOptions &options);

bool has_backup(const std::string &install_root, std::string *previous_version = nullptr,
                std::string *target_version = nullptr);

bool rollback_install(const std::string &install_root, std::string *error = nullptr);
void prune_backups(const std::string &install_root);

} // namespace update
