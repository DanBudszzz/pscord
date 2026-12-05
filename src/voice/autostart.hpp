// ps5-discord - Keeps the background daemon in Payload Manager's autoload list.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Payload Manager (pldmgr) starts the payloads listed in
// /data/pldmgr/autoload.txt when it itself starts at boot. The daemon joins
// that list only while /data/ps5discord/autostart.on exists, so boot
// autostart stays opt-in and a normal install never edits pldmgr's files.
#pragma once

#include <string>

namespace voice::bg::autostart
{

// The opt-in switch. tools/autostart.sh enable creates it; disable removes it.
constexpr const char *kFlagPath = "/data/ps5discord/autostart.on";
constexpr const char *kPldmgrDir = "/data/pldmgr";
constexpr const char *kAutoloadPath = "/data/pldmgr/autoload.txt";
constexpr const char *kConfigPath = "/data/pldmgr/pldmgr_config.txt";
// The payload copy pldmgr launches, and the entry that points at it.
constexpr const char *kPayloadPath = "/data/pldmgr/bg-voice.elf";
// Recorded before enabling so disable can restore the previous pldmgr flag.
constexpr const char *kStatePath = "/data/ps5discord/autostart.state";

// Text helpers: pldmgr stores one entry per line and key=value settings.
// They preserve unrelated lines and are idempotent.
bool has_entry(const std::string &autoload, const std::string &entry);
std::string add_entry(const std::string &autoload, const std::string &entry);
std::string remove_entry(const std::string &autoload, const std::string &entry);
std::string config_get(const std::string &config, const std::string &key);
std::string config_set(const std::string &config, const std::string &key, const std::string &value);

struct Status
{
    bool enabled = false;  // /data/ps5discord/autostart.on exists
    bool entry = false;    // autoload.txt lists our payload
    bool autoload = false; // pldmgr_config.txt has AUTOLOAD_ENABLED=1
    bool payload = false;  // /data/pldmgr/bg-voice.elf exists
    bool current = false;  // the copy matches the installed app payload
};

// True when the opt-in flag exists.
bool enabled();

// Reads the files without changing anything.
Status status();

// Called at daemon start. No-op unless kFlagPath exists. Copies the installed
// app ELF to kPayloadPath, adds the autoload entry and sets AUTOLOAD_ENABLED=1.
// Returns false only when the flag is set and the registration could not be
// completed (for example a missing /data/pldmgr or an unwritable config).
bool sync();

// Removes the flag, the autoload entry, the payload copy and the state file,
// and restores AUTOLOAD_ENABLED to the value recorded before enabling.
bool unregister();

} // namespace voice::bg::autostart
