// PSCord - Local-only service bindings for the foreground application.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef PSCORD_FOREGROUND_ONLY
#include "dc/net/http_server.hpp"
#include "dc/net/utc_clock.hpp"
#include "dc/presence.hpp"
#include "update/updater.hpp"
#include "voice/bg_client.hpp"

// These bindings have no socket, file, process or startup side effects. An old
// service still present on an upgraded console must not be contacted by this edition.
namespace voice::bg
{
bool available()
{
    return false;
}
bool ensure_running(const std::string &, std::string *)
{
    return false;
}
bool ensure_daemon(const std::string &, std::string *)
{
    return false;
}
void set_presence_token(const std::string &)
{
}
void start_presence_link()
{
}
void ensure_party_pump(const std::string &)
{
}
bool join(const JoinInfo &, bool, std::string *)
{
    return false;
}
bool leave(std::string *)
{
    return true;
}
bool set_muted(bool, std::string *)
{
    return false;
}
bool set_deafened(bool, std::string *)
{
    return false;
}
std::string remote_command()
{
    return {};
}
bool set_stream_auto(bool, std::string *)
{
    return false;
}
bool set_stream_source(bool, std::string *)
{
    return false;
}
bool set_stream_preset(int, std::string *)
{
    return false;
}
bool set_presence_yield(bool, std::string *)
{
    return false;
}
std::string status_line()
{
    return {};
}
Status live(const Status &local)
{
    return local;
}
void start_relay(hui::audio::StreamRing *)
{
}
} // namespace voice::bg

namespace dc::presence
{
bool detect(Game *)
{
    return false;
}
std::string update_payload(const Game &, std::int64_t, const std::string &)
{
    return {};
}
std::string icon_asset(const std::string &, const std::string &)
{
    return {};
}
bool take_icon_update()
{
    return false;
}
std::int64_t now_ms()
{
    return net::utc_now_ms();
}
} // namespace dc::presence

namespace dc::net
{
bool HttpServer::start(uint16_t, HttpHandler)
{
    return false;
}
std::string local_ipv4()
{
    return {};
}
} // namespace dc::net

namespace update
{
Updater &Updater::instance()
{
    static Updater updater;
    return updater;
}
Updater::~Updater() = default;
void Updater::start(const std::string &, const std::string &, const std::string &)
{
}
void Updater::retry()
{
}
Status Updater::status() const
{
    Status state;
    state.phase = Phase::current;
    return state;
}
bool Updater::blocking() const
{
    return false;
}
bool Updater::take_restart()
{
    return false;
}
} // namespace update
#endif
