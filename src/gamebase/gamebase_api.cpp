/* PSCord - local HTTP API for the Game Base action card.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The injected card is JS inside Game Base and cannot speak the daemon's line
 * protocol, so it reads and writes a tiny JSON API on the loopback listener.
 */
#include "gamebase/gamebase_api.h"

#include "dc/presence_gateway.hpp"
#include "gamebase/gamebase.h"

#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace gamebase
{
namespace
{

std::string lower(std::string text)
{
    for (char &c : text)
    {
        c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

const char *state_name(dc::stream::Phase phase)
{
    switch (phase)
    {
    case dc::stream::Phase::connecting:
        return "connecting";
    case dc::stream::Phase::live:
        return "live";
    case dc::stream::Phase::paused:
        return "live";
    case dc::stream::Phase::failed:
        return "idle";
    case dc::stream::Phase::idle:
        break;
    }
    return "idle";
}

std::string json_text(const std::string &text)
{
    std::string out;
    for (const char c : text)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
        case '\r':
        case '\t':
            out += ' ';
            break;
        default:
            out.push_back(c);
        }
    }
    return out;
}

std::string status_json()
{
    const auto stream = dc::presence::stream_summary();
    const bool paused = stream.phase == dc::stream::Phase::paused;
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "{\"state\":\"%s\",\"paused\":%s,\"preset\":%d,\"viewer_count\":%u,"
                  "\"fps\":%u,\"bitrate_kbps\":%u,\"dave\":%s,\"armed\":%s,"
                  "\"in_call\":%s,\"source\":\"%s\",\"error\":\"%s\"}",
                  state_name(stream.phase), paused ? "true" : "false", stream.preset,
                  stream.viewers, stream.fps, stream.kbps, stream.dave ? "true" : "false",
                  stream.armed ? "true" : "false", stream.in_call ? "true" : "false",
                  stream.whole_screen ? "screen" : "game", json_text(stream.error).c_str());
    return buf;
}

void send_response(int fd, int code, const std::string &body)
{
    const char *reason = code == 200 ? "OK" : code == 403 ? "Forbidden" : "Not Found";
    char head[256];
    const int n = std::snprintf(head, sizeof(head),
                                "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                                "Content-Length: %zu\r\nConnection: close\r\n"
                                "Cache-Control: no-store\r\n\r\n",
                                code, reason, body.size());
    if (n > 0)
    {
        ::send(fd, head, size_t(n), 0);
    }
    if (!body.empty())
    {
        ::send(fd, body.data(), body.size(), 0);
    }
    ::close(fd);
}

// Read the remaining request headers. The card's fetch sends none we need
// except Origin, which tells a cross-site page apart from the same-origin UI.
std::string read_headers(int fd)
{
    std::string headers;
    char buf[512];
    timeval tv{};
    tv.tv_usec = 200 * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (headers.find("\r\n\r\n") == std::string::npos && headers.size() < 4096)
    {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        headers.append(buf, size_t(n));
    }
    return headers;
}

bool same_origin(const std::string &headers)
{
    const std::string lowered = lower(headers);
    const auto at = lowered.find("\norigin:");
    if (at == std::string::npos)
    {
        return true; // same-origin fetches and non-browser clients omit it
    }
    auto end = lowered.find('\n', at + 1);
    const std::string value = lowered.substr(at + 8, end == std::string::npos ? end : end - at - 8);
    return value.find("127.0.0.1:9191") != std::string::npos ||
           value.find("localhost:9191") != std::string::npos;
}

int query_int(const std::string &path, const char *name)
{
    const std::string key = std::string(name) + "=";
    const auto at = path.find(key);
    if (at == std::string::npos)
    {
        return 0;
    }
    return std::atoi(path.c_str() + at + key.size());
}

} // namespace

bool handle_http(int fd, const std::string &raw)
{
    if (raw.rfind("GET ", 0) != 0 && raw.rfind("POST ", 0) != 0)
    {
        return false;
    }
    const auto line_end = raw.find('\n');
    std::string line = raw.substr(0, line_end);
    while (!line.empty() && line.back() == '\r')
    {
        line.pop_back();
    }
    if (!gamebase::enabled())
    {
        send_response(fd, 404, "{\"error\":\"gamebase disabled\"}");
        return true;
    }

    const auto path_end = line.find(' ', 4);
    const std::string path =
        line.substr(4, path_end == std::string::npos ? path_end : path_end - 4);
    const bool post = line.rfind("POST ", 0) == 0;
    std::string headers = raw.substr(line_end == std::string::npos ? raw.size() : line_end + 1);
    if (headers.find("\r\n\r\n") == std::string::npos)
    {
        headers += read_headers(fd);
    }
    if (!same_origin(headers))
    {
        send_response(fd, 403, "{\"error\":\"cross-origin\"}");
        return true;
    }

    if (!post && path == "/api/status")
    {
        send_response(fd, 200, status_json());
        return true;
    }
    if (post && path.rfind("/api/toggle", 0) == 0)
    {
        const auto stream = dc::presence::stream_summary();
        if (stream.active || stream.phase == dc::stream::Phase::connecting ||
            stream.phase == dc::stream::Phase::live || stream.phase == dc::stream::Phase::paused)
        {
            dc::presence::request_stream(false);
            dc::presence::set_stream_auto(false);
        }
        else if (stream.in_call)
        {
            // The card's button is an explicit start: do not arm auto, or a
            // later game would start a stream the player did not ask for.
            dc::presence::set_stream_auto(false);
            dc::presence::request_stream(true);
        }
        send_response(fd, 200, status_json());
        return true;
    }
    if (post && path.rfind("/api/preset", 0) == 0)
    {
        dc::presence::set_stream_preset(query_int(path, "i"));
        send_response(fd, 200, status_json());
        return true;
    }
    if (post && path.rfind("/api/source", 0) == 0)
    {
        dc::presence::set_stream_source(query_int(path, "screen") != 0);
        send_response(fd, 200, status_json());
        return true;
    }
    send_response(fd, 404, "{\"error\":\"unknown endpoint\"}");
    return true;
}

} // namespace gamebase
