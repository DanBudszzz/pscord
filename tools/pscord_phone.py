#!/usr/bin/env python3
"""PSCord - A user-operated terminal remote for one foreground voice session.
Copyright (C) 2026 Desstann
SPDX-License-Identifier: MIT

On the same Wi-Fi, run `python tools/pscord_phone.py` with a PSK-enabled Python
3.13+ (e.g. Termux). Start phone pairing in PSCord. Scan the on-screen QR as
text, then paste its contents at the hidden prompt here, not in a shell command.
Use `rooms` and `join N` to select an ordinary server voice channel, or `help`
for call controls. `quit` releases the pairing; returning needs a new code.
"""

import getpass
import ipaddress
import json
import re
import socket
import ssl
import sys
import time
import warnings
from dataclasses import dataclass, field

CIPHER = "ECDHE-PSK-CHACHA20-POLY1305"
IDENTITY = "pscord-voice-v1"
LAN = tuple(ipaddress.IPv4Network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))
MAX_REPLY = 16384
HELP = "status | mute | unmute | deafen | undeafen | volume 0–200 | leave | rooms | more | join N | quit"


@dataclass(frozen=True)
class Pairing:
    host: str
    port: int
    key: bytes = field(repr=False)


def parse_pairing(text):
    match = re.fullmatch(r"pscord-voice://([0-9.]{7,15}):([1-9][0-9]{0,4})/v1#([0-9a-f]{64})", text)
    if not match:
        raise ValueError("Invalid PSCord voice QR.")
    try:
        host = ipaddress.IPv4Address(match[1])
    except ipaddress.AddressValueError:
        raise ValueError("Invalid LAN address.") from None
    # The loopback fixture exercises the same controller. Production QR codes contain RFC1918 IPv4.
    if host != ipaddress.IPv4Address("127.0.0.1") and not any(host in network for network in LAN):
        raise ValueError("A local IPv4 address is required.")
    port = int(match[2])
    if not 1 <= port <= 65535:
        raise ValueError("Invalid port.")
    return Pairing(str(host), port, bytes.fromhex(match[3]))


def secure_context(key):
    if not getattr(ssl, "HAS_PSK", False) or not hasattr(ssl.SSLContext, "set_psk_client_callback"):
        raise RuntimeError("A PSK-enabled Python 3.13+ and OpenSSL are required.")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    # This is an exclusively PSK-authenticated suite. Its handshake cannot complete with
    # an anonymous peer or a certificate in place of proof of the out-of-band QR key.
    ctx.set_ciphers(CIPHER)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.options |= ssl.OP_NO_TICKET | ssl.OP_NO_RENEGOTIATION
    ctx.set_psk_client_callback(lambda hint: (IDENTITY, key))
    return ctx


def connect(pairing):
    ctx = secure_context(pairing.key)
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        sock.settimeout(4)
        sock.connect((pairing.host, pairing.port))
        tls = ctx.wrap_socket(sock)
    finally:
        sock.close()  # wrap_socket takes ownership of the connected descriptor on success.
    if tls.version() != "TLSv1.2" or tls.cipher()[0] != CIPHER:
        tls.close()
        raise ValueError("Secure voice pairing was not negotiated.")
    ctx.set_psk_client_callback(None)  # The consumed QR is unnecessary for this connection.
    return tls


def request(tls, command):
    if not re.fullmatch(r"[ -~]{1,63}", command):
        raise ValueError("Invalid voice request.")
    end = time.monotonic() + 4
    tls.settimeout(4)
    tls.sendall(command.encode("ascii") + b"\n")
    data = bytearray()
    while len(data) < MAX_REPLY:
        remaining = end - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("Voice response timed out.")
        tls.settimeout(remaining)
        part = tls.recv(min(4096, MAX_REPLY - len(data)))
        if not part:
            raise ConnectionError("Phone disconnected.")
        data.extend(part)
        if b"\n" in part:
            break
    if not data.endswith(b"\n") or data.count(b"\n") != 1:
        raise ValueError("Invalid voice response.")
    result = json.loads(data)
    if not isinstance(result, dict):
        raise TypeError("Voice response is not an object.")
    return result


def label(text):
    # Discord room names are user content, not terminal control sequences.
    return "".join(c if c.isprintable() else "�" for c in text) or "(unnamed)"


def controller(tls):
    rooms = []
    next_page = None
    print("Paired for foreground voice. Type a command:\n" + HELP)
    while True:
        command = input("voice> ").strip().lower()
        if command == "quit":
            return
        if command in {"rooms", "more"}:
            if command == "more" and next_page is None:
                print("Type rooms to list channels from the beginning.")
                continue
            reply = request(tls, f"rooms {next_page if command == 'more' else 0}")
            if "error" in reply:
                rooms, next_page = [], None
                print(label(reply["error"]))
                continue
            rooms, next_page = reply["rooms"], reply["next"]
            if not isinstance(rooms, list) or len(rooms) > 8 or not (
                next_page is None or type(next_page) is int and 0 <= next_page <= 1000000
            ):
                raise ValueError("Invalid channel page.")
            for i, room in enumerate(rooms, 1):
                if not all(re.fullmatch(r"[1-9][0-9]{0,19}", room[k]) for k in ("guild_id", "channel_id")):
                    raise ValueError("Invalid channel selection.")
                print(f"{i}. {label(room['guild'])} / {label(room['channel'])}")
            if not rooms:
                print("No ordinary server voice channels on this page.")
            if next_page is not None:
                print("Type more for the next page.")
            continue
        if match := re.fullmatch(r"join ([1-9][0-9]?)", command):
            index = int(match[1]) - 1
            if index >= len(rooms):
                print("Type rooms, then join N for a channel shown on that page.")
                continue
            room = rooms[index]
            command = f"join {room['guild_id']} {room['channel_id']}"
        elif match := re.fullmatch(r"volume (0|[1-9][0-9]{0,2})", command):
            if int(match[1]) > 200:
                print("Volume must be between 0 and 200.")
                continue
        elif command not in {"status", "mute", "unmute", "deafen", "undeafen", "leave"}:
            print(HELP)
            continue
        reply = request(tls, command)
        if "error" in reply:
            print(label(reply["error"]))
        elif command == "status":
            if (reply["phase"] not in {"idle", "connecting", "connected", "failed"}
                    or not all(type(reply[k]) is bool for k in ("in_call", "muted", "deafened"))
                    or type(reply["volume"]) is not int or not 0 <= reply["volume"] <= 200):
                raise ValueError("Invalid call state.")
            print(
                f"Voice: {label(reply['phase'])}; in call: {reply['in_call']}; "
                f"muted: {reply['muted']}; deafened: {reply['deafened']}; volume: {reply['volume']}%"
            )
        elif reply.get("ok") is True:
            print("Requested.")
        else:
            raise ValueError("Invalid voice response.")


def main():
    if sys.argv[1:] in (["--help"], ["-h"]):
        print(__doc__.split("\n\n", 1)[1].strip())
        return 0
    if len(sys.argv) != 1 or not sys.stdin.isatty():
        print("Run without arguments in a terminal, then paste the QR at the hidden prompt.", file=sys.stderr)
        return 2
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            pairing = parse_pairing(getpass.getpass("Paste the PSCord voice QR (hidden): ").strip())
        with connect(pairing) as tls:
            del pairing
            controller(tls)
    except (KeyboardInterrupt, EOFError):
        pass
    except RuntimeError as error:
        print(str(error), file=sys.stderr)
        return 1
    except (OSError, ValueError, KeyError, TypeError, getpass.GetPassWarning):
        # Never include a supplied URI, command, TLS key, or remotely supplied payload in diagnostics.
        print("Pairing failed or the phone disconnected. Start a new code in PSCord to reconnect.", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
