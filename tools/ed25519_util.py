#!/usr/bin/env python3
# PSCord - Pure-Python RFC 8032 Ed25519 utilities (zero external dependencies).
# Copyright (C) 2026 Desstann
# SPDX-License-Identifier: MIT
"""Self-contained RFC 8032 Ed25519 keygen, sign, and verify for release tools."""

import hashlib
import os

_P = (1 << 255) - 19
_Q = (1 << 252) + 27742317777372353535851937790883648493
_D = (-121665 * pow(121666, _P - 2, _P)) % _P
_I = pow(2, (_P - 1) // 4, _P)


def _sha512(data: bytes) -> bytes:
    return hashlib.sha512(data).digest()


def _recover_x(y: int, sign: int) -> int:
    if y >= _P:
        raise ValueError("invalid y coordinate")
    x2 = (y * y - 1) * pow(_D * y * y + 1, _P - 2, _P) % _P
    if x2 == 0:
        if sign:
            raise ValueError("invalid sign bit for x=0")
        return 0
    x = pow(x2, (_P + 3) // 8, _P)
    if (x * x - x2) % _P != 0:
        x = (x * _I) % _P
    if (x * x - x2) % _P != 0:
        raise ValueError("point not on curve")
    if (x & 1) != sign:
        x = _P - x
    return x


_BY = (4 * pow(5, _P - 2, _P)) % _P
_BX = _recover_x(_BY, 0)
_B = (_BX, _BY, 1, (_BX * _BY) % _P)
_ZERO = (0, 1, 1, 0)


def _point_add(p1: tuple[int, int, int, int], p2: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    x1, y1, z1, t1 = p1
    x2, y2, z2, t2 = p2
    a = ((y1 - x1) * (y2 - x2)) % _P
    b = ((y1 + x1) * (y2 + x2)) % _P
    c = (2 * _D * t1 * t2) % _P
    d = (2 * z1 * z2) % _P
    e = (b - a) % _P
    f = (d - c) % _P
    g = (d + c) % _P
    h = (b + a) % _P
    return ((e * f) % _P, (g * h) % _P, (f * g) % _P, (e * h) % _P)


def _point_mul(s: int, p: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    r = _ZERO
    q = p
    while s > 0:
        if s & 1:
            r = _point_add(r, q)
        q = _point_add(q, q)
        s >>= 1
    return r


def _point_equal(p1: tuple[int, int, int, int], p2: tuple[int, int, int, int]) -> bool:
    x1, y1, z1, _ = p1
    x2, y2, z2, _ = p2
    return (x1 * z2 - x2 * z1) % _P == 0 and (y1 * z2 - y2 * z1) % _P == 0


def _encode_point(p: tuple[int, int, int, int]) -> bytes:
    x, y, z, _ = p
    zi = pow(z, _P - 2, _P)
    ax = (x * zi) % _P
    ay = (y * zi) % _P
    return (ay | ((ax & 1) << 255)).to_bytes(32, "little")


def _decode_point(enc: bytes) -> tuple[int, int, int, int]:
    if len(enc) != 32:
        raise ValueError("invalid encoded point length")
    v = int.from_bytes(enc, "little")
    y = v & ((1 << 255) - 1)
    sign = v >> 255
    x = _recover_x(y, sign)
    return (x, y, 1, (x * y) % _P)


def _clamp_secret(seed: bytes) -> tuple[int, bytes]:
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be 32 bytes")
    h = _sha512(seed)
    a_bytes = bytearray(h[:32])
    a_bytes[0] &= 248
    a_bytes[31] &= 63
    a_bytes[31] |= 64
    return int.from_bytes(a_bytes, "little"), h[32:]


def keygen() -> tuple[bytes, bytes]:
    seed = os.urandom(32)
    return seed, public_key(seed)


def public_key(seed: bytes) -> bytes:
    a, _ = _clamp_secret(seed)
    return _encode_point(_point_mul(a, _B))


def sign(seed: bytes, msg: bytes) -> bytes:
    a, prefix = _clamp_secret(seed)
    pub = _encode_point(_point_mul(a, _B))
    r = int.from_bytes(_sha512(prefix + msg), "little") % _Q
    cap_r = _encode_point(_point_mul(r, _B))
    k = int.from_bytes(_sha512(cap_r + pub + msg), "little") % _Q
    s = (r + k * a) % _Q
    return cap_r + s.to_bytes(32, "little")


def verify(pub: bytes, msg: bytes, sig: bytes) -> bool:
    if len(pub) != 32 or len(sig) != 64 or pub == b"\x00" * 32:
        return False
    try:
        cap_a = _decode_point(pub)
        cap_r = _decode_point(sig[:32])
    except ValueError:
        return False
    s = int.from_bytes(sig[32:], "little")
    if s >= _Q:
        return False
    k = int.from_bytes(_sha512(sig[:32] + pub + msg), "little") % _Q
    return _point_equal(_point_mul(s, _B), _point_add(cap_r, _point_mul(k, cap_a)))
