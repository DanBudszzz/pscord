/* PSCord - local HTTP API for the Game Base action card.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The injected card is JS inside Game Base and cannot speak the daemon's line
 * protocol, so it reads and writes a tiny JSON API on the loopback listener.
 */
#ifndef GAMEBASE_API_H
#define GAMEBASE_API_H

#include <string>

namespace gamebase
{

// Handles one HTTP request whose first chunk (at least the request line) has
// already been read. Consumes the rest of the request, writes the response and
// closes `fd`. Returns false when the connection is not HTTP (a normal daemon
// command).
bool handle_http(int fd, const std::string &request_line);

} // namespace gamebase

#endif
