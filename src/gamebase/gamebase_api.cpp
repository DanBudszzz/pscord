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

HealthProvider g_health_provider = nullptr;
RecoverHandler g_recover_handler = nullptr;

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
    for (const char raw : text)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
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
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
            {
                out.push_back(raw);
            }
            break;
        }
    }
    return out;
}

std::string status_json()
{
    const auto stream = dc::presence::stream_summary();
    const auto self = dc::presence::voice_self();
    const auto owner = dc::presence::voice_owner();
    const auto directory = dc::presence::directory_snapshot();
    const bool paused = stream.phase == dc::stream::Phase::paused;
    // A rejected STREAM_CREATE never starts a stream session, so its reason
    // only exists on the gateway side. Show that instead of "Not streaming".
    const std::string error = !stream.error.empty() ? stream.error : stream.gateway_error;
    char numbers[256];
    std::snprintf(numbers, sizeof(numbers),
                  "\"preset\":%d,\"viewer_count\":%u,\"fps\":%u,\"bitrate_kbps\":%u,"
                  "\"volume\":%.2f",
                  stream.preset, stream.viewers, stream.fps, stream.kbps,
                  dc::presence::master_gain());
    std::string out =
        std::string("{\"state\":\"") + state_name(stream.phase) +
        "\",\"paused\":" + (paused ? "true" : "false") + "," + numbers +
        ",\"dave\":" + (stream.dave ? "true" : "false") +
        ",\"armed\":" + (stream.armed ? "true" : "false") +
        ",\"in_call\":" + (stream.in_call ? "true" : "false") + ",\"source\":\"" +
        (stream.whole_screen ? "screen" : "game") + "\",\"error\":\"" + json_text(error) +
        "\",\"mute\":" + (self.mute ? "true" : "false") +
        ",\"deaf\":" + (self.deaf ? "true" : "false") +
        ",\"app_on\":" + (dc::presence::voice_app_owns_call() ? "true" : "false") +
        ",\"owner\":\"" +
        (owner == dc::presence::VoiceOwner::daemon ? "daemon"
         : owner == dc::presence::VoiceOwner::app  ? "app"
                                                   : "nobody") +
        "\",\"pending\":" + (dc::presence::remote_command_pending() ? "true" : "false") +
        ",\"channel\":\"" + json_text(directory.current_channel) + "\",\"guild\":\"" +
        json_text(directory.current_guild) + "\"}";
    return out;
}

std::string guilds_json()
{
    const dc::presence::DirectorySnapshot directory = dc::presence::directory_snapshot();
    std::string out = std::string("{\"ok\":true,\"ready\":") +
                      (directory.ready ? "true" : "false") + ",\"current\":\"" +
                      json_text(directory.current_guild) + "\",\"guilds\":[";
    bool first = true;
    for (const dc::presence::DirectoryGuild &guild : directory.guilds)
    {
        if (!first)
        {
            out += ',';
        }
        first = false;
        out += "{\"id\":\"" + json_text(guild.id) + "\",\"name\":\"" + json_text(guild.name) +
               "\",\"channels\":" + std::to_string(guild.channels.size()) + "}";
    }
    out += "]}";
    return out;
}

std::string channels_json(const std::string &guild_id)
{
    const dc::presence::DirectorySnapshot directory = dc::presence::directory_snapshot();
    const dc::presence::DirectoryGuild *found = nullptr;
    for (const dc::presence::DirectoryGuild &guild : directory.guilds)
    {
        if (guild.id == guild_id)
        {
            found = &guild;
        }
    }
    if (found == nullptr)
    {
        return "{\"ok\":false,\"error\":\"unknown server\"}";
    }
    std::string out = "{\"ok\":true,\"guild\":\"" + json_text(found->name) + "\",\"guild_id\":\"" +
                      json_text(found->id) + "\",\"current\":\"" +
                      json_text(directory.current_channel) + "\",\"channels\":[";
    bool first = true;
    for (const dc::presence::DirectoryChannel &channel : found->channels)
    {
        if (!first)
        {
            out += ',';
        }
        first = false;
        out += "{\"id\":\"" + json_text(channel.id) + "\",\"name\":\"" + json_text(channel.name) +
               "\",\"type\":" + std::to_string(channel.type) + ",\"category\":\"" +
               json_text(channel.category) + "\",\"members\":[";
        bool first_member = true;
        for (const dc::presence::DirectoryPerson &person : channel.people)
        {
            if (!first_member)
            {
                out += ',';
            }
            first_member = false;
            char gain[32];
            std::snprintf(gain, sizeof(gain), "%.2f", dc::presence::user_gain(person.id));
            out += "{\"id\":\"" + json_text(person.id) + "\",\"name\":\"" + json_text(person.name) +
                   "\",\"mute\":" + (person.mute ? "true" : "false") +
                   ",\"deaf\":" + (person.deaf ? "true" : "false") +
                   ",\"stream\":" + (person.streaming ? "true" : "false") +
                   ",\"self\":" + (person.self ? "true" : "false") + ",\"gain\":" + gain + "}";
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

std::string call_json()
{
    const dc::presence::DirectorySnapshot directory = dc::presence::directory_snapshot();
    if (directory.current_channel.empty())
    {
        return "{\"ok\":true,\"in_call\":false}";
    }
    const dc::presence::DirectoryGuild *guild = nullptr;
    const dc::presence::DirectoryChannel *channel = nullptr;
    for (const dc::presence::DirectoryGuild &g : directory.guilds)
    {
        if (g.id != directory.current_guild)
        {
            continue;
        }
        guild = &g;
        for (const dc::presence::DirectoryChannel &c : g.channels)
        {
            if (c.id == directory.current_channel)
            {
                channel = &c;
            }
        }
    }
    std::string out = "{\"ok\":true,\"in_call\":true,\"guild_id\":\"" +
                      json_text(directory.current_guild) + "\",\"channel_id\":\"" +
                      json_text(directory.current_channel) + "\",\"guild\":\"" +
                      json_text(guild ? guild->name : std::string()) + "\",\"channel\":\"" +
                      json_text(channel ? channel->name : std::string()) + "\",\"people\":[";
    bool first = true;
    if (channel != nullptr)
    {
        for (const dc::presence::DirectoryPerson &person : channel->people)
        {
            if (!first)
            {
                out += ',';
            }
            first = false;
            char gain[32];
            std::snprintf(gain, sizeof(gain), "%.2f", dc::presence::user_gain(person.id));
            out += "{\"id\":\"" + json_text(person.id) + "\",\"name\":\"" + json_text(person.name) +
                   "\",\"mute\":" + (person.mute ? "true" : "false") +
                   ",\"deaf\":" + (person.deaf ? "true" : "false") +
                   ",\"stream\":" + (person.streaming ? "true" : "false") +
                   ",\"self\":" + (person.self ? "true" : "false") + ",\"gain\":" + gain + "}";
        }
    }
    out += "]}";
    return out;
}

void send_response(int fd, int code, const std::string &body,
                   const char *content_type = "application/json")
{
    const char *reason = code == 200   ? "OK"
                         : code == 400 ? "Bad Request"
                         : code == 403 ? "Forbidden"
                         : code == 409 ? "Conflict"
                                       : "Not Found";
    const bool is_html = std::string(content_type).find("text/html") != std::string::npos;
    std::string head = "HTTP/1.1 " + std::to_string(code) + " " + reason +
                       "\r\nContent-Type: " + content_type +
                       "\r\nContent-Length: " + std::to_string(body.size()) +
                       "\r\nConnection: close"
                       "\r\nCache-Control: no-store"
                       "\r\nX-Content-Type-Options: nosniff"
                       "\r\nX-Frame-Options: DENY"
                       "\r\nReferrer-Policy: no-referrer";
    if (is_html)
    {
        head += "\r\nContent-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; "
                "script-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data:";
    }
    else
    {
        head += "\r\nContent-Security-Policy: default-src 'none'";
    }
    head += "\r\n\r\n";
    ::send(fd, head.data(), head.size(), 0);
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

std::string header_value(const std::string &headers, const char *name);

std::string host_part(std::string host);

bool same_origin(const std::string &headers)
{
    const std::string origin = header_value(headers, "origin");
    if (origin.empty())
    {
        return true; // same-origin fetches and non-browser clients omit it
    }
    const std::string hp = host_part(origin);
    return hp == "127.0.0.1:9191" || hp == "localhost:9191";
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

std::string query_text(const std::string &path, const char *name)
{
    const std::string key = std::string(name) + "=";
    const auto at = path.find(key);
    if (at == std::string::npos)
    {
        return {};
    }
    const auto begin = at + key.size();
    const auto end = path.find('&', begin);
    return path.substr(begin, end == std::string::npos ? end : end - begin);
}

// Percent-decoding for the two values that come from user input: a server and
// channel id are digits, but the gain control is a decimal and could arrive
// encoded by a stricter browser.
std::string query_value(const std::string &path, const char *name)
{
    std::string text = query_text(path, name);
    std::string out;
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 2 < text.size())
        {
            const auto hex = [](char c) -> int
            {
                if (c >= '0' && c <= '9')
                {
                    return c - '0';
                }
                if (c >= 'a' && c <= 'f')
                {
                    return c - 'a' + 10;
                }
                if (c >= 'A' && c <= 'F')
                {
                    return c - 'A' + 10;
                }
                return -1;
            };
            const int hi = hex(text[i + 1]);
            const int lo = hex(text[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                out.push_back(char(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i] == '+' ? ' ' : text[i]);
    }
    return out;
}

// Discord ids are decimal snowflakes. They end up in an OP 4, sometimes built
// by the app with string concatenation, so anything else (quotes, a space, an
// injected field) is refused rather than escaped.
bool snowflake(const std::string &text)
{
    if (text.empty() || text.size() > 24)
    {
        return false;
    }
    for (const char c : text)
    {
        if (!std::isdigit(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }
    return true;
}

float query_float(const std::string &path, const char *name)
{
    const std::string text = query_text(path, name);
    return text.empty() ? -1.0f : float(std::atof(text.c_str()));
}

std::string header_value(const std::string &headers, const char *name)
{
    // Prefix a newline so the first header, which follows the request line, is
    // found by the same search as the rest.
    const std::string lowered = "\n" + lower(headers);
    const std::string key = std::string("\n") + name + ":";
    const auto at = lowered.find(key);
    if (at == std::string::npos)
    {
        return {};
    }
    auto begin = at + key.size();
    auto end = lowered.find('\n', begin);
    if (end == std::string::npos)
    {
        end = lowered.size();
    }
    while (begin < end && (lowered[begin] == ' ' || lowered[begin] == '\t'))
    {
        ++begin;
    }
    while (end > begin &&
           (lowered[end - 1] == ' ' || lowered[end - 1] == '\t' || lowered[end - 1] == '\r'))
    {
        --end;
    }
    return lowered.substr(begin, end - begin);
}

// A dotted-quad, so a DNS-rebinding host name in Host is refused even when it
// resolves to this console.
bool is_ipv4_literal(const std::string &host)
{
    int dots = 0;
    int value = 0;
    int digits = 0;
    for (const char c : host)
    {
        if (c == '.')
        {
            if (digits == 0 || value > 255)
            {
                return false;
            }
            ++dots;
            value = 0;
            digits = 0;
            continue;
        }
        if (c < '0' || c > '9')
        {
            return false;
        }
        value = value * 10 + (c - '0');
        ++digits;
        if (digits > 3)
        {
            return false;
        }
    }
    return dots == 3 && digits > 0 && value <= 255;
}

std::string host_part(std::string host)
{
    if (host.rfind("http://", 0) == 0)
    {
        host = host.substr(7);
    }
    else if (host.rfind("https://", 0) == 0)
    {
        return {}; // the remote is plain HTTP
    }
    const auto slash = host.find('/');
    if (slash != std::string::npos)
    {
        host.resize(slash);
    }
    return host;
}

// The LAN page posts from the console's own address, so its Origin must be
// exactly the Host it addressed. A page on another origin (a website, or a
// rebound name) is refused: this listener can start and stop a broadcast.
bool same_host(const std::string &headers)
{
    const std::string host = header_value(headers, "host");
    const auto colon = host.rfind(':');
    const std::string name = colon == std::string::npos ? host : host.substr(0, colon);
    if (!is_ipv4_literal(name) && name != "localhost")
    {
        return false;
    }
    const std::string origin = header_value(headers, "origin");
    if (origin.empty())
    {
        return true; // curl and same-origin GETs omit it
    }
    return host_part(origin) == host;
}

// "POST /api/toggle HTTP/1.1" -> "/api/toggle". The method length differs, so
// the path starts at the first space and ends at the second.
std::string request_path(const std::string &line)
{
    const auto first = line.find(' ');
    if (first == std::string::npos)
    {
        return {};
    }
    const auto second = line.find(' ', first + 1);
    return line.substr(first + 1, second == std::string::npos ? second : second - first - 1);
}

// One implementation for the card and the remote. Returns false when the path
// is not ours, so each surface can decide what to do with the request.
bool api_route(const std::string &path, bool post, int &code, std::string &body)
{
    if (!post && path == "/api/status")
    {
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/toggle", 0) == 0)
    {
        const auto stream = dc::presence::stream_summary();
        if (stream.active || stream.phase == dc::stream::Phase::connecting ||
            stream.phase == dc::stream::Phase::live || stream.phase == dc::stream::Phase::paused)
        {
            dc::presence::request_stream_command(false);
        }
        else if (stream.in_call)
        {
            // An explicit start: do not arm auto, or a later game would start a
            // stream the player did not ask for.
            dc::presence::set_stream_auto(false);
            dc::presence::request_stream_command(true);
        }
        code = 200;
        body = status_json();
        return true;
    }
    // The page sends the state it wants, not a toggle: two quick taps used to
    // start and immediately cancel, which read as "Go Live works half the
    // time". Both are idempotent.
    if (post && path.rfind("/api/start", 0) == 0)
    {
        // Arming with no channel would leave auto-start on and surprise the
        // player with a stream the next time a game starts, which is exactly
        // what an explicit remote start promises not to do.
        const auto stream = dc::presence::stream_summary();
        if (stream.in_call)
        {
            dc::presence::set_stream_auto(false);
            dc::presence::request_stream_command(true);
        }
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/stop", 0) == 0)
    {
        dc::presence::request_stream_command(false);
        code = 200;
        body = status_json();
        return true;
    }
    if (!post && path.rfind("/api/snapshot", 0) == 0)
    {
        // One response for the whole page. Four independent polls per second
        // left a phone's connection pool competing with the tap that followed.
        const std::string guild_id = query_text(path, "guild");
        code = 200;
        body = std::string("{\"status\":") + status_json() + ",\"call\":" + call_json() +
               ",\"guilds\":" + guilds_json() + ",\"channels\":" + channels_json(guild_id) + "}";
        return true;
    }
    if (post && path.rfind("/api/preset", 0) == 0)
    {
        dc::presence::set_stream_preset(query_int(path, "i"));
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/source", 0) == 0)
    {
        dc::presence::set_stream_source(query_int(path, "screen") != 0);
        code = 200;
        body = status_json();
        return true;
    }
    if (!post && path.rfind("/api/guilds", 0) == 0)
    {
        code = 200;
        body = guilds_json();
        return true;
    }
    if (!post && path.rfind("/api/channels", 0) == 0)
    {
        code = 200;
        body = channels_json(query_text(path, "guild"));
        return true;
    }
    if (!post && path.rfind("/api/call", 0) == 0)
    {
        code = 200;
        body = call_json();
        return true;
    }
    // ---- Voice -------------------------------------------------------------
    // The same commands the console's own UI runs: join and leave are OP 4s,
    // mute and deafen are the self flags, and the levels are local to the
    // daemon's mixer so they never tell Discord (or anyone) to change volume.
    if (post && path.rfind("/api/join", 0) == 0)
    {
        dc::presence::VoiceCommand command;
        command.kind = dc::presence::VoiceCommand::Kind::join;
        command.guild_id = query_value(path, "guild");
        command.channel_id = query_value(path, "channel");
        if ((command.guild_id.empty() || snowflake(command.guild_id)) &&
            snowflake(command.channel_id))
        {
            dc::presence::request_voice(command);
        }
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/leave", 0) == 0)
    {
        dc::presence::VoiceCommand command;
        command.kind = dc::presence::VoiceCommand::Kind::leave;
        dc::presence::request_voice(command);
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/mute", 0) == 0)
    {
        const bool on = query_int(path, "on") != 0;
        dc::presence::set_self_flags(on, dc::presence::voice_self().deaf);
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/deafen", 0) == 0)
    {
        // Discord treats deafen as mute plus no audio. Following that here keeps
        // the page, the engine and the voice state telling the same story.
        const bool on = query_int(path, "on") != 0;
        dc::presence::set_self_flags(on, on);
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/volume", 0) == 0)
    {
        const float level = query_float(path, "v");
        if (level >= 0.0f)
        {
            dc::presence::set_master_gain(level);
        }
        code = 200;
        body = status_json();
        return true;
    }
    if (post && path.rfind("/api/gain", 0) == 0)
    {
        const std::string user = query_value(path, "user");
        const float level = query_float(path, "v");
        if (snowflake(user) && level >= 0.0f)
        {
            dc::presence::set_user_gain(user, level);
        }
        code = 200;
        body = status_json();
        return true;
    }
    if (!post && (path == "/api/health" || path.rfind("/api/health?", 0) == 0))
    {
        code = 200;
        body = g_health_provider
                   ? g_health_provider()
                   : "{\"ok\":true,\"backup_available\":false,\"caps\":{\"features\":{}}}";
        return true;
    }
    return false;
}

// Self-contained: the phone has no route to a CDN, and the page must not need
// one. Same JSON API the card uses.
const char kRemotePage[] = R"PSCORD_HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="theme-color" content="#0a0d13">
<title>PSCord Remote</title>
<style>
:root{
  color-scheme:dark;
  --bg:#0a0d13;--card:#121722;--sunken:#0d131c;--line:#202a3a;--line-2:#2c3a50;
  --text:#e9eef7;--muted:#9aa9bf;--faint:#7386a0;
  --accent:#5865f2;--accent-soft:#8f9bff;--live:#3ddc84;--warn:#f0b429;--danger:#c8455a;
  --r:16px;
}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html{-webkit-text-size-adjust:100%}
body{margin:0;min-height:100vh;background:var(--bg);color:var(--text);
  font:15px/1.45 -apple-system,BlinkMacSystemFont,"Segoe UI",system-ui,Roboto,sans-serif;
  padding:max(16px,env(safe-area-inset-top)) max(14px,env(safe-area-inset-right))
          max(24px,env(safe-area-inset-bottom)) max(14px,env(safe-area-inset-left));}
main{width:100%;max-width:460px;margin:0 auto;display:flex;flex-direction:column;gap:14px}
h1,h2,p{margin:0}
button{font:inherit;color:inherit;background:none;border:0;cursor:pointer}
button:focus-visible,input:focus-visible{outline:2px solid var(--accent-soft);outline-offset:2px}

/* header */
.top{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:2px 4px}
.brand{display:flex;align-items:center;gap:10px;min-width:0}
.mark{display:grid;place-items:center;width:30px;height:30px;border-radius:9px;
  background:linear-gradient(160deg,#6572ff,#404bc4);color:#fff;font-weight:800;font-size:15px;
  box-shadow:0 4px 12px rgba(88,101,242,.28)}
h1{font-size:16px;font-weight:700;letter-spacing:.01em;white-space:nowrap}
h1 span{color:var(--muted);font-weight:500}
.links{display:flex;align-items:center;gap:7px;font-size:12px;color:var(--muted);white-space:nowrap}
.dot{width:9px;height:9px;border-radius:50%;background:#55627a;transition:background .2s,box-shadow .2s}
.dot.live{background:var(--live);box-shadow:0 0 0 4px rgba(61,220,132,.16)}
.dot.busy{background:var(--warn);box-shadow:0 0 0 4px rgba(240,180,41,.14)}
.dot.off{background:var(--danger);box-shadow:0 0 0 4px rgba(200,69,90,.14)}

/* cards */
.card{background:var(--card);border:1px solid var(--line);border-radius:var(--r);padding:16px}
.sec-head{display:flex;align-items:baseline;justify-content:space-between;gap:10px;margin-bottom:12px}
h2{font-size:13px;font-weight:650;letter-spacing:.08em;text-transform:uppercase;color:var(--muted)}
.where{font-size:12px;color:var(--faint);text-align:right;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}

/* Go Live */
.live-head{display:flex;align-items:flex-start;justify-content:space-between;gap:12px;margin-bottom:14px}
.eyebrow{font-size:11px;font-weight:600;letter-spacing:.09em;text-transform:uppercase;color:var(--faint)}
.live-state{font-size:26px;font-weight:750;letter-spacing:-.01em;margin-top:2px}
.live-sub{font-size:13px;color:var(--muted);min-height:19px;margin-top:1px}
.stats{display:flex;gap:14px;flex:none;padding-top:4px}
.stat{text-align:right}
.stat b{display:block;font-size:16px;font-variant-numeric:tabular-nums}
.stat span{font-size:11px;letter-spacing:.07em;text-transform:uppercase;color:var(--faint)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;min-height:44px;
  padding:0 16px;border-radius:12px;background:var(--sunken);border:1px solid var(--line-2);
  font-size:14px;font-weight:600;transition:transform .12s,background .16s,border-color .16s,opacity .16s}
.btn:active{transform:scale(.985)}
.btn[disabled]{opacity:.45;cursor:default}
.btn[aria-busy="true"]{opacity:.6;cursor:progress}
.btn.primary{background:var(--accent);border-color:transparent;color:#fff}
.btn.stop{background:var(--danger);border-color:transparent;color:#fff}
.btn.big{width:100%;min-height:50px;font-size:16px;font-weight:700;margin-bottom:12px}
.grid2{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:8px}
.grid2 + .grid2{margin-top:8px}
.seg{min-height:40px;padding:0 8px;border-radius:10px;background:var(--sunken);
  border:1px solid var(--line);font-size:13px;font-weight:600;color:var(--muted);
  white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.seg.on{color:#dfe4ff;background:#1d2440;border-color:#4553c9}
.hint{font-size:11px;color:var(--faint);margin-top:9px;line-height:1.5}
.banner{padding:10px 12px;border-radius:12px;background:#261d0f;border:1px solid #6b4e1b;
  color:#f6d98c;font-size:12px;line-height:1.4;display:none}
.banner.show{display:block}

/* voice */
.self{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;margin-bottom:14px}
.toggle{display:flex;flex-direction:column;align-items:center;justify-content:center;gap:3px;
  min-height:62px;border-radius:12px;background:var(--sunken);border:1px solid var(--line);
  font-size:12px;font-weight:600;color:var(--muted);transition:background .16s,border-color .16s,color .16s}
.toggle svg{width:20px;height:20px;stroke:currentColor;fill:none;stroke-width:1.8;
  stroke-linecap:round;stroke-linejoin:round}
.toggle[aria-pressed="true"]{color:#ffd7dc;background:#2a1720;border-color:#5b2a38}
.toggle.danger{color:#f3aab5}
.toggle.danger:active{background:#331a22}
.toggle small{font-size:11px;font-weight:500;color:var(--faint)}
.toggle[aria-pressed="true"] small{color:#d59aa6}

.slider-row{display:grid;grid-template-columns:auto 1fr auto;align-items:center;gap:10px;
  margin:4px 0 12px;font-size:12px;color:var(--muted)}
.slider-row output{font-variant-numeric:tabular-nums;color:var(--faint);min-width:38px;text-align:right}
input[type=range]{-webkit-appearance:none;appearance:none;width:100%;height:28px;background:transparent;margin:0}
input[type=range]::-webkit-slider-runnable-track{height:6px;border-radius:3px;background:var(--line-2)}
input[type=range]::-moz-range-track{height:6px;border-radius:3px;background:var(--line-2)}
input[type=range]::-webkit-slider-thumb{-webkit-appearance:none;width:22px;height:22px;margin-top:-8px;
  border-radius:50%;background:#dfe4ff;border:3px solid var(--accent);box-shadow:0 2px 6px rgba(0,0,0,.4)}
input[type=range]::-moz-range-thumb{width:18px;height:18px;border-radius:50%;background:#dfe4ff;
  border:3px solid var(--accent)}

.people{display:flex;flex-direction:column;gap:8px}
.person{background:var(--sunken);border:1px solid var(--line);border-radius:12px;padding:9px 11px}
.prow{display:flex;align-items:center;gap:9px}
.avatar{flex:none;display:grid;place-items:center;width:28px;height:28px;border-radius:9px;
  background:#1c2638;color:#b6c4da;font-size:12px;font-weight:700}
.pname{min-width:0;flex:1;font-size:14px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.pname em{font-style:normal;font-size:11px;font-weight:600;color:var(--faint);margin-left:6px}
.pname em.live{color:var(--live)}
.mini{flex:none;min-height:32px;padding:0 11px;border-radius:9px;border:1px solid var(--line-2);
  background:#141b28;font-size:12px;font-weight:600;color:var(--muted)}
.mini[aria-pressed="true"]{color:#ffc9d1;border-color:#5b2a38;background:#241119}
.pslider{display:grid;grid-template-columns:1fr auto;align-items:center;gap:10px;margin-top:2px}
.pslider output{font-size:11px;color:var(--faint);font-variant-numeric:tabular-nums;min-width:34px;text-align:right}
.pslider input[type=range]{height:26px}
.empty{font-size:13px;color:var(--muted);padding:2px 2px 4px}

/* browse */
.chips{display:flex;gap:8px;overflow-x:auto;padding:2px 2px 10px;margin:0 -2px;scrollbar-width:none}
.chips::-webkit-scrollbar{display:none}
.chip{flex:none;max-width:160px;min-height:38px;padding:0 13px;border-radius:10px;
  background:var(--sunken);border:1px solid var(--line);font-size:13px;font-weight:600;color:var(--muted);
  overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.chip.on{color:#e7e9ff;background:#1d2440;border-color:#4553c9}
.channels{display:flex;flex-direction:column;gap:6px}
.cat{font-size:11px;font-weight:700;letter-spacing:.09em;text-transform:uppercase;
  color:var(--faint);margin:8px 2px 1px}
.channel{display:flex;align-items:center;gap:10px;padding:8px 9px 8px 11px;border-radius:11px;
  background:var(--sunken);border:1px solid var(--line)}
.channel.here{background:#111c2b;border-color:#2f5f9e}
.chinfo{min-width:0;flex:1}
.chinfo b{display:block;font-size:14px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.chinfo span{display:block;font-size:11px;color:var(--faint);margin-top:1px;
  overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.channel .btn{min-height:36px;padding:0 13px;font-size:13px;flex:none}
.channel.here .btn{background:#2b3f5c;border-color:#3d5a83;color:#dbe8ff}
.browse-empty{padding:6px 2px}

footer{text-align:center;font-size:11px;color:var(--faint);padding:2px 0 4px}
footer.err{color:#ff9aa7}
.toast{position:fixed;left:50%;bottom:max(18px,env(safe-area-inset-bottom));transform:translate(-50%,14px);
  background:#1b2433;border:1px solid var(--line-2);color:var(--text);font-size:13px;
  padding:10px 16px;border-radius:999px;opacity:0;pointer-events:none;transition:.2s;z-index:9;
  box-shadow:0 8px 24px rgba(0,0,0,.45);max-width:90vw}
.toast.show{opacity:1;transform:translate(-50%,0)}
.sr{position:absolute;width:1px;height:1px;overflow:hidden;clip:rect(0 0 0 0);white-space:nowrap}
@media (prefers-reduced-motion:reduce){*{transition:none!important;animation:none!important}}
@media (max-width:340px){
  .stats{gap:9px}.live-state{font-size:22px}.toggle{font-size:11px}
  .toggle small{display:none}
}
</style>
</head>
<body>
<main>
  <header class="top">
    <div class="brand">
      <span class="mark" aria-hidden="true">P</span>
      <h1>PSCord <span>Remote</span></h1>
    </div>
    <div class="links"><span id="dot" class="dot"></span><span id="linkText">Connecting</span></div>
  </header>
  <div id="healthBanner" class="banner" role="status" aria-live="polite"></div>

  <section class="card" aria-labelledby="liveTitle">
    <div class="live-head">
      <div>
        <p class="eyebrow" id="liveTitle">Go Live</p>
        <p class="live-state" id="liveState">Not streaming</p>
        <p class="live-sub" id="liveSub">Join a voice channel first</p>
      </div>
      <div class="stats" aria-label="Stream statistics">
        <div class="stat"><b id="viewers">–</b><span>Viewers</span></div>
        <div class="stat"><b id="fps">–</b><span>FPS</span></div>
        <div class="stat"><b id="kbps">–</b><span>kbps</span></div>
      </div>
    </div>
    <button id="go" class="btn primary big" disabled>Go Live</button>
    <div class="grid2" id="presets" role="group" aria-label="Stream quality">
      <button class="seg" data-i="0">720p · 30</button>
      <button class="seg" data-i="1">720p · 60</button>
      <button class="seg" data-i="2">1080p · 30</button>
      <button class="seg" data-i="3">1080p · 60</button>
    </div>
    <div class="grid2" id="sources" role="group" aria-label="Capture source">
      <button class="seg" data-s="0">Game only</button>
      <button class="seg" data-s="1">Whole screen</button>
    </div>
    <p class="hint" id="qhint">Quality and source apply to the next start; a running stream keeps its own.</p>
  </section>

  <section class="card" aria-labelledby="voiceTitle">
    <div class="sec-head">
      <h2 id="voiceTitle">Voice</h2>
      <span class="where" id="where">Not in a call</span>
    </div>
    <div id="callBody" hidden>
      <div class="self">
        <button class="toggle" id="mute" aria-pressed="false">
          <svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 3a3 3 0 0 0-3 3v5a3 3 0 0 0 6 0V6a3 3 0 0 0-3-3Z"/><path d="M5 11a7 7 0 0 0 14 0M12 18v3"/></svg>
          <span>Mic</span><small id="muteHint">On</small>
        </button>
        <button class="toggle" id="deafen" aria-pressed="false">
          <svg viewBox="0 0 24 24" aria-hidden="true"><path d="M4 15v-3a8 8 0 0 1 16 0v3"/><path d="M4 15h3v5H5a1 1 0 0 1-1-1v-4ZM20 15h-3v5h2a1 1 0 0 0 1-1v-4Z"/></svg>
          <span>Sound</span><small id="deafenHint">On</small>
        </button>
        <button class="toggle danger" id="leave">
          <svg viewBox="0 0 24 24" aria-hidden="true"><path d="M10 4H6a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h4"/><path d="M15 8l4 4-4 4M19 12H9"/></svg>
          <span>Leave</span><small>&nbsp;</small>
        </button>
      </div>
      <label class="slider-row" for="volume">
        <span>Call volume</span>
        <input id="volume" type="range" min="0" max="1" step="0.01" value="1" aria-label="Call volume">
        <output id="volumeOut" for="volume">100%</output>
      </label>
      <div class="people" id="people"></div>
    </div>
    <p class="empty" id="callEmpty">Not in a call. Pick a channel below to join.</p>
  </section>

  <section class="card" aria-labelledby="browseTitle">
    <div class="sec-head">
      <h2 id="browseTitle">Servers &amp; channels</h2>
      <span class="where" id="browseHint">Voice channels</span>
    </div>
    <div class="chips" id="guilds" role="tablist" aria-label="Servers"><button class="chip" disabled>Loading…</button></div>
    <div class="channels" id="channels"><p class="empty browse-empty">Open PSCord once to load your servers.</p></div>
  </section>

  <footer id="foot">PSCord background daemon</footer>
</main>
<div class="toast" id="toast" role="status" aria-live="polite"></div>
<script>
const $=id=>document.getElementById(id);
const presets=[...document.querySelectorAll('#presets button')];
const sources=[...document.querySelectorAll('#sources button')];
const s={
  status:null,call:null,guilds:null,guildId:null,channels:null,
  dragging:new Set(),offline:false,
  go:null,            // {start:bool, at} optimistic Go Live
  act:null            // {type:'join'|'leave', channel, at}
};
let toastTimer=0,gainTimer=0,pollTimer=0,polling=false,lastSig='';
const rows=new Map(),chips=new Map(),peopleRows=new Map();

function toast(text){
  const el=$('toast');el.textContent=text;el.classList.add('show');
  clearTimeout(toastTimer);toastTimer=setTimeout(()=>el.classList.remove('show'),2200);
}
function pct(value){return Math.round(value*100)+'%';}
function initial(name){return (name||'?').trim().charAt(0).toUpperCase();}
function text(id,value){const e=$(id);if(e&&e.textContent!==value)e.textContent=value;}
function enc(v){return encodeURIComponent(v||'');}

/* ---- status ---- */
function renderStatus(){
  const v=s.status;if(!v)return;
  const starting=!!(s.go&&s.go.start),stopping=!!(s.go&&!s.go.start);
  const connecting=v.state==='connecting';
  const live=v.state==='live'||v.paused;
  const inCall=!!v.in_call;
  const dot=live?'live':(starting||stopping||connecting)?'busy':s.offline?'off':'';
  $('dot').className='dot '+dot;
  text('linkText',s.offline?'Reconnecting':starting?'Starting':stopping?'Stopping'
    :live?'Live':connecting?'Going live':inCall?'In voice':'Ready');
  text('liveState',starting||connecting?'Going live…':stopping?'Stopping…'
    :live?(v.paused?'Live · paused':'Live'):v.error?'Go Live failed':'Not streaming');
  text('liveSub',starting||connecting?'Waiting for Discord…'
    :stopping?'Ending the stream…'
    :live?((v.source==='screen'?'Whole screen':'Game capture')+(v.dave?' · DAVE':''))
    :v.error?v.error
    :inCall?(v.armed?'Armed — starts with the game':'Ready in this voice channel')
    :'Join a voice channel first');
  text('viewers',live?String(v.viewer_count):'–');
  text('fps',live?String(v.fps||'–'):'–');
  text('kbps',live?String(v.bitrate_kbps||'–'):'–');
  const go=$('go');
  const label=starting?'Starting…':stopping?'Stopping…':connecting?'Cancel'
    :live?'Stop Go Live':'Go Live';
  if(go.textContent!==label)go.textContent=label;
  go.className='btn big '+(starting||stopping||live||connecting?'stop':'primary');
  go.setAttribute('aria-busy',starting||stopping?'true':'false');
  go.disabled=starting||stopping||(!live&&!connecting&&!inCall);
  presets.forEach((b,i)=>b.classList.toggle('on',i===v.preset));
  sources.forEach(b=>b.classList.toggle('on',(b.dataset.s==='1')===(v.source==='screen')));
  $('mute').setAttribute('aria-pressed',v.mute?'true':'false');
  $('deafen').setAttribute('aria-pressed',v.deaf?'true':'false');
  text('muteHint',v.mute?'Muted':'On');
  text('deafenHint',v.deaf?'Off':'On');
  if(!s.dragging.has('volume')&&document.activeElement!==$('volume')){
    $('volume').value=v.volume;$('volumeOut').textContent=pct(v.volume);
  }
}

/* ---- current call ---- */
function renderCall(){
  const c=s.call;
  const inCall=!!(c&&c.in_call);
  const act=s.act;
  const leaving=!!(act&&act.type==='leave');
  $('callBody').hidden=!inCall;
  $('callEmpty').hidden=inCall;
  $('leave').setAttribute('aria-busy',leaving?'true':'false');
  $('leave').disabled=!!act;
  text('where',leaving?'Leaving…'
    :inCall?(c.guild?c.guild+' · ':'')+(c.channel||'Voice')
    :act?'Joining…':'Not in a call');
  renderPeople(inCall&&c?c.people||[]:[]);
}

function renderPeople(people){
  const box=$('people');
  if(!people.length){
    peopleRows.clear();
    box.textContent='';
    const p=document.createElement('p');
    p.className='empty';p.textContent='Nobody else is here yet.';box.appendChild(p);
    return;
  }
  if(box.firstElementChild&&box.firstElementChild.className==='empty')box.textContent='';
  const seen=new Set();
  people.forEach((person,index)=>{
    seen.add(person.id);
    let row=peopleRows.get(person.id);
    if(!row){
      row=makePerson(person);
      peopleRows.set(person.id,row);
    }
    if(box.children[index]!==row.el)box.insertBefore(row.el,box.children[index]||null);
    updatePerson(row,person);
  });
  for(const [id,row] of peopleRows){
    if(!seen.has(id)){row.el.remove();peopleRows.delete(id);}
  }
}

function makePerson(person){
  const el=document.createElement('div');el.className='person';
  const top=document.createElement('div');top.className='prow';
  const av=document.createElement('span');av.className='avatar';
  av.setAttribute('aria-hidden','true');
  const name=document.createElement('span');name.className='pname';
  top.appendChild(av);top.appendChild(name);
  const row={el,av,name,tags:[],mute:null,range:null,out:null,person};
  el.appendChild(top);
  if(!person.self){
    const mute=document.createElement('button');mute.className='mini';
    mute.onclick=()=>setGain(row.person,row.person.gain<0.02?1:0);
    top.appendChild(mute);row.mute=mute;
    const wrap=document.createElement('label');wrap.className='pslider';
    const range=document.createElement('input');range.type='range';
    range.min='0';range.max='1';range.step='0.01';
    const out=document.createElement('output');
    range.oninput=()=>{s.dragging.add(row.person.id);out.textContent=pct(parseFloat(range.value));
      clearTimeout(gainTimer);gainTimer=setTimeout(()=>sendGain(row.person.id,range.value),140);};
    range.onchange=()=>{s.dragging.delete(row.person.id);sendGain(row.person.id,range.value);};
    wrap.appendChild(range);wrap.appendChild(out);
    el.appendChild(wrap);row.range=range;row.out=out;
  }
  return row;
}

function updatePerson(row,person){
  row.person=person;
  row.av.textContent=initial(person.name);
  // Rebuild the small name tags only when their text changes.
  row.tags.forEach(t=>t.remove());row.tags=[];
  row.name.textContent=person.name;
  if(person.self){const em=document.createElement('em');em.textContent='You';row.name.appendChild(em);row.tags.push(em);}
  if(person.stream){const em=document.createElement('em');em.className='live';em.textContent='Live';row.name.appendChild(em);row.tags.push(em);}
  if(person.mute||person.deaf){
    const em=document.createElement('em');em.textContent=person.deaf?'Deafened':'Muted';
    row.name.appendChild(em);row.tags.push(em);
  }
  if(row.mute){
    row.mute.textContent=person.gain<0.02?'Unmute':'Mute';
    row.mute.setAttribute('aria-pressed',person.gain<0.02?'true':'false');
    row.mute.setAttribute('aria-label',(person.gain<0.02?'Unmute ':'Mute ')+person.name);
    if(!s.dragging.has(person.id)){
      row.range.value=person.gain;row.out.textContent=pct(person.gain);
    }
    row.range.setAttribute('aria-label','Volume for '+person.name);
  }
}

/* ---- servers and channels ---- */
function renderGuilds(){
  const box=$('guilds');
  const list=(s.guilds&&s.guilds.guilds)||[];
  if(!list.length){
    chips.forEach(c=>c.el.remove());chips.clear();
    if(box.firstElementChild&&box.firstElementChild.className==='chip')box.textContent='';
    const b=document.createElement('button');b.className='chip';b.disabled=true;
    b.textContent=s.guilds?'No servers yet':'Loading…';box.appendChild(b);
    return;
  }
  if(box.firstElementChild&&box.firstElementChild.disabled)box.textContent='';
  const seen=new Set();
  list.forEach((guild,index)=>{
    seen.add(guild.id);
    let chip=chips.get(guild.id);
    if(!chip){
      const b=document.createElement('button');b.className='chip';b.setAttribute('role','tab');
      b.onclick=()=>selectGuild(guild.id);
      chip={el:b};chips.set(guild.id,chip);
      box.appendChild(b);
    }
    if(box.children[index]!==chip.el)box.insertBefore(chip.el,box.children[index]||null);
    if(chip.el.textContent!==guild.name)chip.el.textContent=guild.name;
    chip.el.title=guild.name;
    const on=guild.id===s.guildId;
    chip.el.classList.toggle('on',on);
    chip.el.setAttribute('aria-selected',on?'true':'false');
  });
  for(const [id,chip] of chips){if(!seen.has(id)){chip.el.remove();chips.delete(id);}}
}

function selectGuild(id){
  if(s.guildId===id)return;
  s.guildId=id;s.channels=null;
  rows.forEach(r=>r.el.remove());rows.clear();
  renderGuilds();renderChannels();pollNow();
}

function channelButton(channel,here){
  if(s.act&&s.act.channel===channel.id)
    return [s.act.type==='leave'?'Leaving…':'Joining…',true];
  return [here?'Leave':'Join',false];
}

function renderChannels(){
  const box=$('channels');
  const d=s.channels;
  const list=(d&&d.channels)||[];
  if(!list.length){
    rows.forEach(r=>r.el.remove());rows.clear();
    const message=!s.guilds?'Open PSCord once to load your servers.'
      :d&&d.ok?'No voice channels in this server.':'Server list unavailable.';
    const p=box.firstElementChild;
    if(p&&p.className==='empty browse-empty'){
      if(p.textContent!==message)p.textContent=message;
    }else{
      box.textContent='';const q=document.createElement('p');
      q.className='empty browse-empty';q.textContent=message;box.appendChild(q);
    }
    return;
  }
  if(box.firstElementChild&&box.firstElementChild.className==='empty browse-empty')box.textContent='';
  let category=null;
  let index=0;
  const keep=new Set();
  list.forEach(ch=>{
    if(ch.category&&ch.category!==category){
      category=ch.category;
      let label=box.children[index];
      if(!label||label.className!=='cat'){
        label=document.createElement('p');label.className='cat';
        box.insertBefore(label,box.children[index]||null);
      }
      if(label.textContent!==category)label.textContent=category;
      keep.add(label);
      index++;
    }
    let row=rows.get(ch.id);
    if(!row){
      row=makeChannelRow(ch);
      rows.set(ch.id,row);
    }
    if(box.children[index]!==row.el)box.insertBefore(row.el,box.children[index]||null);
    keep.add(row.el);
    index++;
    updateChannelRow(row,ch,d);
  });
  for(const node of [...box.children]){
    if(!keep.has(node))node.remove();
  }
  for(const [id,row] of rows){if(!keep.has(row.el))rows.delete(id);}
}

function makeChannelRow(ch){
  const el=document.createElement('div');el.className='channel';
  const info=document.createElement('div');info.className='chinfo';
  const name=document.createElement('b');
  const meta=document.createElement('span');
  info.appendChild(name);info.appendChild(meta);
  const btn=document.createElement('button');btn.className='btn';
  btn.onclick=()=>onChannelTap(ch.id);
  el.appendChild(info);el.appendChild(btn);
  return {el,name,meta,btn,channel:ch};
}

function updateChannelRow(row,ch,d){
  const here=ch.id===(d.current||'');
  row.channel=ch;
  row.el.classList.toggle('here',here);
  if(row.name.textContent!==ch.name)row.name.textContent=ch.name;
  const count=(ch.members||[]).length;
  const meta=(here?'You are here':count?count+(count===1?' person':' people'):'Empty')+
    (ch.type===13?' · Stage':'');
  if(row.meta.textContent!==meta)row.meta.textContent=meta;
  const [label,pending]=channelButton(ch,here);
  if(row.btn.textContent!==label)row.btn.textContent=label;
  row.btn.disabled=pending;
  row.btn.setAttribute('aria-busy',pending?'true':'false');
  row.btn.setAttribute('aria-label',(label==='Leave'?'Leave ':'Join ')+ch.name);
}

function onChannelTap(id){
  if(s.act)return;
  const d=s.channels;
  const ch=(d&&d.channels||[]).find(c=>c.id===id);
  if(!ch)return;
  if(id===(d.current||''))leaveCall();else joinCall(d.guild_id||s.guildId,ch.id,ch.name);
}

/* ---- actions ---- */
async function ship(path){
  try{
    const r=await fetch(path,{method:'POST',cache:'no-store'});
    if(!r.ok)throw 0;
    markOnline();
    return await r.json();
  }catch(e){
    markOffline();toast('Command failed');return null;
  }
}
function markOnline(){s.offline=false;text('foot','PSCord background daemon');$('foot').classList.remove('err');}
function markOffline(){s.offline=true;text('foot','Console unreachable');$('foot').classList.add('err');}

function setGain(person,value){
  person.gain=value;
  const row=peopleRows.get(person.id);
  if(row)updatePerson(row,person);
  sendGain(person.id,value);
}
async function sendGain(id,value){
  const data=await ship('api/gain?user='+enc(id)+'&v='+value);
  if(data&&data.state)s.status=data;
}

async function joinCall(guild,channel,name){
  if(s.act)return;
  s.act={type:'join',channel,at:Date.now()};
  toast('Joining '+(name||'voice')+'…');
  renderChannels();renderCall();
  await ship('api/join?guild='+enc(guild)+'&channel='+enc(channel));
  pollNow();
}

async function leaveCall(){
  if(s.act)return;
  s.act={type:'leave',channel:(s.channels&&s.channels.current)||'',at:Date.now()};
  toast('Leaving the call…');
  renderChannels();renderCall();
  await ship('api/leave');
  pollNow();
}

function goLive(){
  const v=s.status;
  if(!v||s.go)return;
  const live=v.state==='live'||v.paused||v.state==='connecting';
  // Remember the failure text showing at tap time: a retry must not be marked
  // failed by the error from the previous attempt before the daemon clears it.
  s.go={start:!live,at:Date.now(),error:v.error||''};
  renderStatus();
  ship(live?'api/stop':'api/start');
  pollNow();
}

$('mute').onclick=()=>{
  if(!s.status)return;
  const on=!s.status.mute;s.status.mute=on;renderStatus();
  ship('api/mute?on='+(on?1:0));
};
$('deafen').onclick=()=>{
  if(!s.status)return;
  const on=!s.status.deaf;s.status.deaf=on;s.status.mute=on;renderStatus();
  ship('api/deafen?on='+(on?1:0));
};
$('leave').onclick=leaveCall;
$('volume').oninput=()=>{
  s.dragging.add('volume');$('volumeOut').textContent=pct(parseFloat($('volume').value));
  clearTimeout(gainTimer);gainTimer=setTimeout(()=>ship('api/volume?v='+$('volume').value),140);
};
$('volume').onchange=()=>{
  s.dragging.delete('volume');ship('api/volume?v='+$('volume').value);
};
$('go').onclick=goLive;
presets.forEach(b=>b.onclick=()=>{
  if(s.status){s.status.preset=Number(b.dataset.i);renderStatus();}
  ship('api/preset?i='+b.dataset.i).then(d=>{
    if(d&&d.state&&!s.go){s.status=d;renderStatus();}
  });
});
sources.forEach(b=>b.onclick=()=>{
  if(s.status){s.status.source=b.dataset.s==='1'?'screen':'game';renderStatus();}
  ship('api/source?screen='+b.dataset.s).then(d=>{
    if(d&&d.state&&!s.go){s.status=d;renderStatus();}
  });
});

/* ---- polling ---- */
// One snapshot per tick instead of four endpoints: a phone has six sockets per
// host, and the tap that follows must never queue behind a poll.
function applyStatus(v){
  s.status=v;
  const now=Date.now();
  if(s.go){
    const started=!s.go.start&&(v.state==='idle'&&!v.armed);
    const running=s.go.start&&(v.state==='connecting'||v.state==='live'||v.paused);
    // Only a new message means this attempt failed; the one from the previous
    // attempt is still on screen when the tap lands.
    const failed=!!v.error&&v.error!==s.go.error;
    if(started||running||failed){s.go=null;}
    else if(now-s.go.at>12000){
      s.go=null;toast(v.error||'Go Live did not start');
    }
  }
  if(s.act){
    if(s.act.type==='join'&&s.call&&s.call.in_call&&s.call.channel_id===s.act.channel){
      s.act=null;
    }else if(s.act.type==='leave'&&s.call&&!s.call.in_call){
      s.act=null;
    }else if(now-s.act.at>12000){
      s.act=null;toast('The call did not change');
    }
  }
}

function applySnapshot(d){
  if(d.guilds){
    s.guilds=d.guilds;
    const list=d.guilds.guilds||[];
    if(!list.some(g=>g.id===s.guildId)){
      s.guildId=d.guilds.current||(list[0]&&list[0].id)||null;
      s.channels=null;
    }
    renderGuilds();
  }
  if(d.call){s.call=d.call;}
  if(d.status)applyStatus(d.status);
  const wanted=s.guildId||'';
  if(d.channels&&(d.channels.guild_id||'')===wanted){s.channels=d.channels;}
  renderStatus();renderCall();renderChannels();
}

async function poll(){
  if(polling)return;
  polling=true;
  try{
    const r=await fetch('api/snapshot?guild='+enc(s.guildId),{cache:'no-store'});
    if(!r.ok)throw 0;
    const data=await r.json();
    const sig=JSON.stringify([data.status,data.call,data.guilds&&data.guilds.guilds,
      data.channels&&data.channels.channels,data.channels&&data.channels.current,
      s.act,s.go]);
    if(sig!==lastSig){lastSig=sig;applySnapshot(data);}
    markOnline();
  }catch(e){
    markOffline();
    renderStatus();
  }finally{
    polling=false;
    const fast=s.go||s.act||s.offline||(s.guildId&&!s.channels);
    clearTimeout(pollTimer);
    pollTimer=setTimeout(poll,fast?450:1200);
  }
}

function pollNow(){
  clearTimeout(pollTimer);
  pollTimer=setTimeout(poll,0);
}

document.addEventListener('visibilitychange',()=>{if(!document.hidden)pollNow();});
window.addEventListener('online',pollNow);
async function pollHealth(){
  try{
    const r=await fetch('api/health',{cache:'no-store'});
    if(!r.ok)return;
    const h=await r.json();
    const feats=(h.caps&&h.caps.features)||{};
    const notes=[];
    for(const [k,v] of Object.entries(feats)){
      if(k==='gamebase_card')continue;
      if(v&&(v.state==='tripped'||v.state==='unsupported'||v.state==='degraded')&&v.reason){
        notes.push(v.reason);
      }
    }
    const b=$('healthBanner');
    if(notes.length){b.textContent=notes[0];b.classList.add('show');}
    else{b.textContent='';b.classList.remove('show');}
  }catch(e){}
}
poll();
pollHealth();
setInterval(pollHealth,10000);
</script>
</body>
</html>
)PSCORD_HTML";

} // namespace

void set_health_provider(HealthProvider provider)
{
    g_health_provider = provider;
}

void set_recover_handler(RecoverHandler handler)
{
    g_recover_handler = handler;
}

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

    const std::string path = request_path(line);
    int code = 0;
    std::string body;
    if (api_route(path, post, code, body))
    {
        send_response(fd, code, body);
        return true;
    }
    send_response(fd, 404, "{\"error\":\"unknown endpoint\"}");
    return true;
}

bool handle_web(int fd, const std::string &raw)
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
    const bool post = line.rfind("POST ", 0) == 0;
    std::string headers = raw.substr(line_end == std::string::npos ? raw.size() : line_end + 1);
    if (headers.find("\r\n\r\n") == std::string::npos)
    {
        headers += read_headers(fd);
    }
    if (!same_host(headers))
    {
        send_response(fd, 403, "{\"error\":\"cross-origin\"}");
        return true;
    }
    // Any request from the page means someone is looking: hold the gateway
    // session open even with the app closed and no title running, so the
    // server list below stays populated. It expires 45 s after the last hit.
    dc::presence::note_directory_view();
    const std::string path = request_path(line);
    if (!post && (path == "/" || path == "/index.html"))
    {
        send_response(fd, 200, kRemotePage, "text/html; charset=utf-8");
        return true;
    }
    if (post && path.rfind("/api/recover", 0) == 0)
    {
        const std::string origin = header_value(headers, "origin");
        if (origin.empty() || query_text(path, "confirm") != "rollback")
        {
            send_response(fd, 403, "{\"ok\":false,\"error\":\"confirmation required\"}");
            return true;
        }
        if (dc::presence::voice_app_owns_call())
        {
            send_response(fd, 409, "{\"ok\":false,\"error\":\"close app before rollback\"}");
            return true;
        }
        std::string err;
        if (g_recover_handler && g_recover_handler(&err))
        {
            send_response(fd, 200, "{\"ok\":true,\"rolled_back\":true}");
            return true;
        }
        send_response(fd, 409,
                      "{\"ok\":false,\"error\":\"" +
                          json_text(err.empty() ? std::string("rollback_unavailable") : err) +
                          "\"}");
        return true;
    }
    int code = 0;
    std::string body;
    if (api_route(path, post, code, body))
    {
        send_response(fd, code, body);
        return true;
    }
    send_response(fd, 404, "{\"error\":\"unknown endpoint\"}");
    return true;
}

} // namespace gamebase
