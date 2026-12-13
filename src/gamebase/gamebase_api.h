/* PSCord - local HTTP API for the Game Base action card.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The injected card is JS inside Game Base and cannot speak the daemon's line
 * protocol, so it reads and writes a tiny JSON API on the loopback listener.
 */
#ifndef GAMEBASE_API_H
#define GAMEBASE_API_H

#include <cstdint>
#include <string>

namespace gamebase
{

// Handles one HTTP request whose first chunk (at least the request line) has
// already been read. Consumes the rest of the request, writes the response and
// closes `fd`. Returns false when the connection is not HTTP (a normal daemon
// command).
bool handle_http(int fd, const std::string &request_line);

// The LAN remote: `GET /` serves the phone control page and `/api/*` answers
// the same JSON the card uses. Unlike handle_http this does not depend on the
// Game Base flag, because the remote is the firmware-independent way to start
// Go Live. Only the web surface is exposed on this listener; the daemon's line
// protocol stays on loopback.
bool handle_web(int fd, const std::string &request_line);

// The port the LAN remote listens on. Separate from 9191 so a LAN client can
// never reach LINK, RELAY, PUMP or the stream commands.
constexpr uint16_t kWebPort = 9192;

using HealthProvider = std::string (*)();
using RecoverHandler = bool (*)(std::string *error);

void set_health_provider(HealthProvider provider);
void set_recover_handler(RecoverHandler handler);

} // namespace gamebase

#endif
