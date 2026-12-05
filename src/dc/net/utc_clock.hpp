// ps5-discord - Console clock corrected by Discord's HTTP Date header.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Rich Presence timestamps are Unix milliseconds, and Discord renders the
// elapsed time itself: a start in the future shows 0:00 forever. A PS5 clock
// that drifted (no NTP, a long sleep, a wrong timezone set by hand) therefore
// freezes the activity timer. Every Discord handshake carries the server's
// UTC time in its Date header, so the offset is learned for free at connect
// time and applied to every timestamp sent afterwards. Ported from
// ps5-discord-ng's stream_ws_utc_now_ms (MIT, Copyright (c) 2026 geodox).
#pragma once

#include <cstdint>
#include <string>

namespace dc::net
{

// Parses the last Date: header in a block of HTTP headers (IMF-fixdate,
// "Sun, 06 Nov 1994 08:49:37 GMT") into Unix seconds. False when absent or
// malformed. Exposed for tests.
bool parse_http_date(const std::string &headers, std::int64_t *epoch_seconds);

// Learns the difference between the console clock and the server clock from a
// header block. Ignores blocks without a usable Date.
void sync_utc_from_http_date(const std::string &headers);

// Console clock plus the learned offset, in milliseconds since the epoch.
std::int64_t utc_now_ms();

// The learned offset in seconds (0 until a Date header has been seen).
std::int64_t utc_offset_seconds();

} // namespace dc::net
