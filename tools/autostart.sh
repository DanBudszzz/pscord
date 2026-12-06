#!/usr/bin/env bash
# ps5-discord - Register the background daemon with Payload Manager (pldmgr).
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Payload Manager starts every entry in /data/pldmgr/autoload.txt when it
# itself starts at boot. This tool publishes the daemon at
# /data/pldmgr/bg-voice.elf, adds it to that list and sets AUTOLOAD_ENABLED=1.
# disable removes all three and restores the previous AUTOLOAD_ENABLED value.
#
# The daemon repeats the registration itself at startup while
# /data/ps5discord/autostart.on exists, which is how the boot copy stays
# current after an app update. This tool is the one-time switch and the
# recovery path when the daemon is not running.
#
# Usage: PS5_HOST=<ip> tools/autostart.sh [enable|disable|status]
#
# Both files are backed up as *.pscord.bak before the first change.

set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
action=${1:-status}
host=${PS5_HOST:-}
port=${FTP_PORT:-2121}
user=${PS5_FTP_USER:-anonymous}
password=${PS5_FTP_PASSWORD:-codex}
elf=${AUTOSTART_ELF:-"$root/build/bg-voice.elf"}

[[ $# -le 1 && ($action == enable || $action == disable || $action == status) ]] || {
    echo "usage: PS5_HOST=<ip> tools/autostart.sh [enable|disable|status]" >&2
    exit 2
}
[[ $host =~ ^[A-Za-z0-9][A-Za-z0-9.-]*$ ]] || {
    echo "PS5_HOST must be an IPv4 address or hostname" >&2
    exit 2
}
[[ $port =~ ^[0-9]+$ ]] && (( 10#$port >= 1 && 10#$port <= 65535 )) || {
    echo "FTP_PORT must be between 1 and 65535" >&2
    exit 2
}
command -v python3 >/dev/null || { echo "missing required command: python3" >&2; exit 2; }
if [[ $action == enable ]]; then
    [[ -s $elf ]] || {
        echo "missing $elf; run 'make app' (or tools/build-bg-voice.sh) first" >&2
        exit 2
    }
fi

python3 - "$host" "$port" "$user" "$password" "$action" "$elf" <<'PY'
from ftplib import FTP, error_perm
from io import BytesIO
from pathlib import Path
from posixpath import dirname, join
import sys

host, port, user, password, action, elf_name = sys.argv[1:]
PLDMGR = "/data/pldmgr"
CONFIG = join(PLDMGR, "pldmgr_config.txt")
AUTOLOAD = join(PLDMGR, "autoload.txt")
PAYLOAD = join(PLDMGR, "bg-voice.elf")
# The daemon republishes the installed app copy over PAYLOAD at every start
# while autostart is on, so both copies have to carry the same build.
INSTALLED = "/data/homebrew/PPSA99190/payload/bg-voice.elf"
ENTRY = PAYLOAD
DATA = "/data/ps5discord"
FLAG = join(DATA, "autostart.on")
STATE = join(DATA, "autostart.state")
LOCAL_ELF = Path(elf_name)


def fail(message):
    print(message, file=sys.stderr)
    raise SystemExit(1)


def reply_code(error):
    return str(error).split(maxsplit=1)[0]


def is_directory(ftp, path):
    current = ftp.pwd()
    try:
        ftp.cwd(path)
        return True
    except error_perm:
        return False
    finally:
        try:
            ftp.cwd(current)
        except error_perm:
            pass


def ensure_directory(ftp, path):
    current = ""
    for component in path.strip("/").split("/"):
        current += f"/{component}"
        try:
            ftp.mkd(current)
        except error_perm as error:
            if reply_code(error) != "550":
                raise
            previous = ftp.pwd()
            try:
                ftp.cwd(current)
            finally:
                ftp.cwd(previous)


def list_entries(ftp, path):
    current = ftp.pwd()
    try:
        ftp.cwd(path)
        return {
            name: facts
            for name, facts in ftp.mlsd()
            if name not in {".", ".."}
        }
    except error_perm:
        return None
    finally:
        try:
            ftp.cwd(current)
        except error_perm:
            pass


def remote_entry(ftp, path):
    entries = list_entries(ftp, dirname(path))
    return None if entries is None else entries.get(path.rsplit("/", 1)[-1])


def exists_remote(ftp, path):
    return remote_entry(ftp, path) is not None


def read_remote(ftp, path):
    if not exists_remote(ftp, path):
        return None
    buffer = BytesIO()
    ftp.retrbinary(f"RETR {path}", buffer.write, blocksize=256 * 1024)
    return buffer.getvalue()


def delete_remote(ftp, path):
    try:
        ftp.sendcmd(f"DELE {path}")
        return True
    except error_perm as error:
        if reply_code(error) == "550":
            return False
        raise


def write_remote(ftp, path, data):
    directory = dirname(path)
    temporary = join(directory, f".{path.rsplit('/', 1)[-1]}.upload")
    ensure_directory(ftp, directory)
    delete_remote(ftp, temporary)
    ftp.storbinary(f"STOR {temporary}", BytesIO(data), blocksize=256 * 1024)
    delete_remote(ftp, path)
    ftp.rename(temporary, path)


def read_text(ftp, path):
    data = read_remote(ftp, path)
    return None if data is None else data.decode("utf-8", "surrogateescape")


def write_text(ftp, path, text):
    write_remote(ftp, path, text.encode("utf-8", "surrogateescape"))


def entry_key(line):
    return line.strip()


def has_entry(text, entry):
    return any(entry_key(line) == entry for line in text.splitlines())


def add_entry(text, entry):
    if has_entry(text, entry):
        return text
    if text and not text.endswith("\n"):
        text += "\n"
    return text + entry + "\n"


def remove_entry(text, entry):
    return "".join(line for line in text.splitlines(keepends=True)
                   if entry_key(line) != entry)


def config_get(text, key):
    for line in text.splitlines():
        line = line.rstrip("\r")
        if line.startswith(key + "="):
            return line[len(key) + 1:]
    return ""


def config_set(text, key, value):
    lines = []
    seen = False
    for line in text.splitlines(keepends=True):
        bare = line.rstrip("\r\n")
        if bare.startswith(key + "="):
            lines.append(f"{key}={value}\n")
            seen = True
        else:
            lines.append(line)
    if not seen:
        if text and not text.endswith("\n"):
            lines.append("\n")
        lines.append(f"{key}={value}\n")
    return "".join(lines)


def backup(ftp, path):
    if not exists_remote(ftp, path):
        return
    if exists_remote(ftp, path + ".pscord.bak"):
        return
    data = read_remote(ftp, path)
    if data is None:
        fail(f"cannot read {path} for the backup")
    write_remote(ftp, path + ".pscord.bak", data)
    print(f"backup: {path}.pscord.bak")


def previous_flag(ftp):
    state = read_text(ftp, STATE)
    if state is not None:
        value = config_get(state, "AUTOLOAD_ENABLED")
        if value in {"0", "1"}:
            return value, True
    config = read_text(ftp, CONFIG) or ""
    value = config_get(config, "AUTOLOAD_ENABLED")
    return (value if value in {"0", "1"} else "0"), state is not None


def show_status(ftp):
    installed = is_directory(ftp, PLDMGR)
    print(f"Payload Manager: {PLDMGR}")
    print(f"  installed: {'yes' if installed else 'no'}")

    config = read_text(ftp, CONFIG)
    if config is None:
        print("AUTOLOAD_ENABLED: unset (pldmgr default is 0)")
    else:
        value = config_get(config, "AUTOLOAD_ENABLED")
        print(f"AUTOLOAD_ENABLED: {value or 'unset'} (pldmgr default is 0)")

    autoload = read_text(ftp, AUTOLOAD) or ""
    found = next((number for number, line in enumerate(autoload.splitlines(), 1)
                  if entry_key(line) == ENTRY), None)
    print(f"autoload entry: {'registered on line ' + str(found) if found else 'absent'}")

    facts = remote_entry(ftp, PAYLOAD)
    if facts is None:
        print("daemon payload: missing")
    else:
        size = facts.get("size", "")
        print(f"daemon payload: {int(size):,} bytes" if size.isdigit() else "daemon payload: present")
        if LOCAL_ELF.is_file():
            remote = read_remote(ftp, PAYLOAD)
            print(f"  matches {LOCAL_ELF}: {'yes' if remote == LOCAL_ELF.read_bytes() else 'no'}")
        else:
            print(f"  local build not found at {LOCAL_ELF}; cannot compare")

    print(f"PSCord autostart flag: {'on' if exists_remote(ftp, FLAG) else 'off'}")
    state = read_text(ftp, STATE)
    if state is not None:
        value = config_get(state, "AUTOLOAD_ENABLED")
        print(f"saved previous AUTOLOAD_ENABLED: {value or 'unset'}")


def enable(ftp):
    if not is_directory(ftp, PLDMGR):
        fail("Payload Manager is not installed: /data/pldmgr does not exist")
    if not LOCAL_ELF.is_file() or LOCAL_ELF.stat().st_size == 0:
        fail(f"missing or empty local payload: {LOCAL_ELF}")

    ensure_directory(ftp, DATA)
    previous, has_state = previous_flag(ftp)
    if not has_state:
        write_text(ftp, STATE, f"AUTOLOAD_ENABLED={previous}\n")
        print(f"state: saved previous AUTOLOAD_ENABLED={previous}")

    config = read_text(ftp, CONFIG)
    autoload = read_text(ftp, AUTOLOAD)
    if config is not None:
        backup(ftp, CONFIG)
    if autoload is not None:
        backup(ftp, AUTOLOAD)

    local = LOCAL_ELF.read_bytes()
    targets = [PAYLOAD]
    if is_directory(ftp, dirname(INSTALLED)):
        targets.append(INSTALLED)
    for path in targets:
        remote = read_remote(ftp, path)
        if remote != local:
            write_remote(ftp, path, local)
            print(f"payload: uploaded {LOCAL_ELF} to {path}")
        else:
            print(f"payload: {path} already current")

    new_autoload = add_entry(autoload or "", ENTRY)
    if new_autoload != (autoload or ""):
        write_text(ftp, AUTOLOAD, new_autoload)
        print(f"autoload.txt: added {ENTRY}")
    else:
        print("autoload.txt: entry already present")

    new_config = config_set(config or "", "AUTOLOAD_ENABLED", "1")
    if new_config != (config or ""):
        write_text(ftp, CONFIG, new_config)
        print("pldmgr_config.txt: AUTOLOAD_ENABLED=1")
    else:
        print("pldmgr_config.txt: AUTOLOAD_ENABLED already 1")

    if not exists_remote(ftp, FLAG):
        write_remote(ftp, FLAG, b"1\n")
        print("autostart flag: created")
    else:
        print("autostart flag: already present")

    print()
    print("Boot autostart is registered. Payload Manager runs its list the next")
    print("time it starts, so reboot or restart Payload Manager. Open PSCord")
    print("once after installing or signing in so the daemon has a token.")


def disable(ftp):
    if delete_remote(ftp, FLAG):
        print("autostart flag: removed")
    else:
        print("autostart flag: already absent")

    if not is_directory(ftp, PLDMGR):
        print("Payload Manager is not installed; nothing else to remove")
        return

    previous, _ = previous_flag(ftp)
    config = read_text(ftp, CONFIG)
    autoload = read_text(ftp, AUTOLOAD)
    if config is not None:
        backup(ftp, CONFIG)
    if autoload is not None:
        backup(ftp, AUTOLOAD)

    if autoload is not None:
        new_autoload = remove_entry(autoload, ENTRY)
        if new_autoload != autoload:
            write_text(ftp, AUTOLOAD, new_autoload)
            print(f"autoload.txt: removed {ENTRY}")
        else:
            print("autoload.txt: entry already absent")

    if config is not None:
        new_config = config_set(config, "AUTOLOAD_ENABLED", previous)
        if new_config != config:
            write_text(ftp, CONFIG, new_config)
            print(f"pldmgr_config.txt: restored AUTOLOAD_ENABLED={previous}")
        else:
            print(f"pldmgr_config.txt: AUTOLOAD_ENABLED already {previous}")

    if delete_remote(ftp, PAYLOAD):
        print(f"payload: removed {PAYLOAD}")
    else:
        print("payload: already absent")
    delete_remote(ftp, STATE)
    print("Boot autostart is disabled; the pldmgr list applies on its next start.")


try:
    with FTP() as ftp:
        ftp.connect(host, int(port), timeout=15)
        ftp.login(user, password)
        if action == "status":
            show_status(ftp)
        elif action == "enable":
            enable(ftp)
        else:
            disable(ftp)
        try:
            ftp.quit()
        except (EOFError, OSError):
            pass
except (OSError, error_perm) as error:
    fail(f"FTP error: {error}")
PY
