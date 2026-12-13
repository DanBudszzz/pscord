// PSCord - Host tests for the LAN Go Live remote.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// The remote is the firmware-independent control surface: a phone opens the
// daemon's page and starts or stops the stream. These tests pin the request
// checks (Host and Origin), the routes and the page itself without a console,
// a network or the Game Base flag.

#include "gamebase/gamebase.h"
#include "gamebase/gamebase_api.h"

#include "dc/presence_gateway.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <string>

#include <gtest/gtest.h>

namespace
{

// The presence layer is the daemon's; the remote only reads the summary and
// asks for a change, so the tests record those calls.
dc::presence::StreamSummary g_state;
dc::presence::DirectorySnapshot g_directory;
dc::presence::VoiceCommand g_voice;
dc::presence::VoiceSelf g_self;
int g_toggle_calls = 0;
int g_preset_calls = 0;
int g_source_calls = 0;
int g_voice_calls = 0;
int g_flag_calls = 0;
int g_gain_calls = 0;
int g_master_calls = 0;
float g_gain = 1.0f;
float g_master = 1.0f;
std::string g_user_gain;
bool g_last_screen = false;
bool g_last_stream = false;
bool g_app_owns_call = false;
bool g_gamebase_enabled = false;
bool g_recover_ok = true;
int g_recover_calls = 0;

std::string mock_health_json()
{
    return "{\"ok\":true,\"backup_available\":true,\"backup_version\":\"01.000.036\","
           "\"caps\":{\"features\":{\"avcap_screen\":{\"state\":\"degraded\","
           "\"reason\":\"Whole screen unavailable on this firmware\"}}}}";
}

bool mock_recover_handler(std::string *error)
{
    ++g_recover_calls;
    if (!g_recover_ok)
    {
        if (error)
            *error = "disk_error";
        return false;
    }
    return true;
}

std::string request(const std::string &method, const std::string &path, const std::string &host,
                    const std::string &origin = {})
{
    std::string raw = method + " " + path + " HTTP/1.1\r\nHost: " + host + "\r\n";
    if (!origin.empty())
    {
        raw += "Origin: " + origin + "\r\n";
    }
    return raw + "Connection: close\r\n\r\n";
}

struct Exchange
{
    bool handled = false;
    std::string text;
};

Exchange call_http_9191(const std::string &raw)
{
    int fds[2] = {-1, -1};
    Exchange out;
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
    {
        return out;
    }
    out.handled = gamebase::handle_http(fds[0], raw);
    if (!out.handled)
    {
        ::close(fds[0]);
    }
    char buf[4096];
    for (;;)
    {
        const ssize_t n = ::recv(fds[1], buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        out.text.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fds[1]);
    return out;
}

Exchange call(const std::string &raw)
{
    int fds[2] = {-1, -1};
    Exchange out;
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
    {
        return out;
    }
    out.handled = gamebase::handle_web(fds[0], raw);
    if (!out.handled)
    {
        ::close(fds[0]);
    }
    char buf[4096];
    for (;;)
    {
        const ssize_t n = ::recv(fds[1], buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        out.text.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fds[1]);
    return out;
}

bool has(const std::string &text, const char *needle)
{
    return text.find(needle) != std::string::npos;
}

} // namespace

namespace dc::presence
{

StreamSummary stream_summary()
{
    return g_state;
}

void request_stream(bool)
{
    ++g_toggle_calls;
}

bool request_stream_command(bool start)
{
    ++g_toggle_calls;
    g_last_stream = start;
    return false;
}

bool remote_command_pending()
{
    return false;
}

bool take_daemon_voice(std::int64_t, VoiceCommand *out)
{
    if (!g_voice_calls)
    {
        return false;
    }
    if (out)
    {
        *out = g_voice;
    }
    return true;
}

void set_stream_auto(bool)
{
}

void set_stream_preset(int index)
{
    ++g_preset_calls;
    g_state.preset = index;
}

void set_stream_source(bool whole_screen)
{
    ++g_source_calls;
    g_last_screen = whole_screen;
    g_state.whole_screen = whole_screen;
}

DirectorySnapshot directory_snapshot()
{
    return g_directory;
}

void note_directory_view()
{
}

void request_voice(const VoiceCommand &command)
{
    g_voice = command;
    ++g_voice_calls;
}

bool take_remote_voice(VoiceCommand *out)
{
    if (!g_voice_calls)
    {
        return false;
    }
    if (out)
    {
        *out = g_voice;
    }
    return true;
}

VoiceOwner voice_owner()
{
    return VoiceOwner::nobody;
}

bool voice_app_owns_call()
{
    return g_app_owns_call;
}

VoiceSelf voice_self()
{
    return g_self;
}

void set_self_flags(bool mute, bool deaf)
{
    g_self.mute = mute;
    g_self.deaf = deaf;
    ++g_flag_calls;
}

void set_user_gain(const std::string &user_id, float gain)
{
    g_user_gain = user_id;
    g_gain = gain;
    ++g_gain_calls;
}

float user_gain(const std::string &)
{
    return g_gain;
}

void set_master_gain(float gain)
{
    g_master = gain;
    ++g_master_calls;
}

float master_gain()
{
    return g_master;
}

} // namespace dc::presence

namespace gamebase
{

// The remote must work with the Game Base card off: that is the whole point.
bool enabled()
{
    return g_gamebase_enabled;
}

} // namespace gamebase

TEST(WebRemote, ServesThePageFromTheConsoleAddress)
{
    const auto reply = call(request("GET", "/", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_TRUE(has(reply.text, "text/html"));
    EXPECT_TRUE(has(reply.text, "PSCord Remote"));
    // The phone controls the call, not only the stream; keep the labels the
    // tests below exercise from drifting out of the page.
    EXPECT_TRUE(has(reply.text, "Call volume"));
    EXPECT_TRUE(has(reply.text, "api/join"));
    EXPECT_TRUE(has(reply.text, "api/gain"));
}

TEST(WebRemote, StatusIsReadableWithGameBaseDisabled)
{
    g_state = dc::presence::StreamSummary{};
    const auto reply = call(request("GET", "/api/status", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_TRUE(has(reply.text, "\"state\":\"idle\""));
    EXPECT_TRUE(has(reply.text, "\"in_call\":false"));
}

TEST(WebRemote, RejectsAnotherOrigin)
{
    const auto reply =
        call(request("GET", "/api/status", "192.0.2.10:9192", "http://evil.example"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "403"));
    EXPECT_TRUE(has(reply.text, "cross-origin"));
}

TEST(WebRemote, RejectsAHostNameSoRebindingDoesNotHelp)
{
    const auto reply = call(request("GET", "/api/status", "ps5.local:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "403"));
}

TEST(WebRemote, AcceptsThePagesOwnOrigin)
{
    const auto reply =
        call(request("GET", "/api/status", "192.0.2.10:9192", "http://192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
}

TEST(WebRemote, TogglesOnlyInsideACall)
{
    g_state = dc::presence::StreamSummary{};
    g_toggle_calls = 0;
    auto reply = call(request("POST", "/api/toggle", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_toggle_calls, 0); // no channel, nothing to publish to

    g_state.in_call = true;
    reply = call(request("POST", "/api/toggle", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_toggle_calls, 1);
}

TEST(WebRemote, StartAndStopCarryTheWantedState)
{
    // The page sends intent, not a toggle: a second tap while "Starting…" is
    // showing must not cancel the start.
    g_state = dc::presence::StreamSummary{};
    g_state.in_call = true;
    g_toggle_calls = 0;
    g_last_stream = false;
    auto reply = call(request("POST", "/api/start", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_EQ(g_toggle_calls, 1);
    EXPECT_TRUE(g_last_stream);

    reply = call(request("POST", "/api/stop", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_toggle_calls, 2);
    EXPECT_FALSE(g_last_stream);
}

TEST(WebRemote, StartWithoutACallDoesNotArm)
{
    // The button is disabled without a channel, but the route must refuse too:
    // arming auto-start would make a later game go live on its own.
    g_state = dc::presence::StreamSummary{};
    g_state.in_call = false;
    g_toggle_calls = 0;
    const auto reply = call(request("POST", "/api/start", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_EQ(g_toggle_calls, 0);
}

TEST(WebRemote, SnapshotCarriesStatusCallAndBrowserInOneReply)
{
    g_state = dc::presence::StreamSummary{};
    g_state.in_call = true;
    g_directory = dc::presence::DirectorySnapshot{};
    g_directory.ready = true;
    g_directory.current_guild = "42";
    g_directory.current_channel = "7";
    dc::presence::DirectoryGuild guild;
    guild.id = "42";
    guild.name = "Test Server";
    dc::presence::DirectoryChannel channel;
    channel.id = "7";
    channel.name = "Lounge";
    channel.category = "Voice";
    channel.type = 2;
    channel.position = 1001;
    guild.channels.push_back(channel);
    g_directory.guilds.push_back(guild);

    const auto reply = call(request("GET", "/api/snapshot?guild=42", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_TRUE(has(reply.text, "\"status\":"));
    EXPECT_TRUE(has(reply.text, "\"call\":"));
    EXPECT_TRUE(has(reply.text, "\"guilds\":"));
    EXPECT_TRUE(has(reply.text, "\"channels\":"));
    EXPECT_TRUE(has(reply.text, "Lounge"));
    EXPECT_TRUE(has(reply.text, "\"channel_id\":\"7\""));
}

TEST(WebRemote, AppliesThePresetAndSource)
{
    g_preset_calls = 0;
    g_source_calls = 0;
    auto reply = call(request("POST", "/api/preset?i=2", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_EQ(g_preset_calls, 1);
    EXPECT_EQ(g_state.preset, 2);

    reply = call(request("POST", "/api/source?screen=1", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_source_calls, 1);
    EXPECT_TRUE(g_last_screen);
}

TEST(WebRemote, ListsServersAndChannels)
{
    g_directory = dc::presence::DirectorySnapshot{};
    g_directory.ready = true;
    g_directory.current_channel = "7";
    dc::presence::DirectoryGuild guild;
    guild.id = "42";
    guild.name = "Test Server";
    dc::presence::DirectoryChannel channel;
    channel.id = "7";
    channel.name = "Lounge";
    channel.category = "Voice";
    channel.type = 2;
    channel.position = 1001;
    dc::presence::DirectoryPerson ana;
    ana.id = "1";
    ana.name = "Ana";
    dc::presence::DirectoryPerson bo;
    bo.id = "2";
    bo.name = "Bo";
    bo.self = true;
    channel.people = {ana, bo};
    guild.channels.push_back(channel);
    g_directory.guilds.push_back(guild);

    auto reply = call(request("GET", "/api/guilds", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK")) << reply.text;
    EXPECT_TRUE(has(reply.text, "Test Server"));
    EXPECT_TRUE(has(reply.text, "\"channels\":1"));

    reply = call(request("GET", "/api/channels?guild=42", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK")) << reply.text;
    EXPECT_TRUE(has(reply.text, "Lounge"));
    EXPECT_TRUE(has(reply.text, "Ana"));
    EXPECT_TRUE(has(reply.text, "\"current\":\"7\""));
}

TEST(WebRemote, UnknownServerIsReportedWithoutFailing)
{
    g_directory = dc::presence::DirectorySnapshot{};
    const auto reply = call(request("GET", "/api/channels?guild=999", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_TRUE(has(reply.text, "\"ok\":false"));
}

TEST(WebRemote, UnknownRouteIsNotFound)
{
    const auto reply = call(request("GET", "/api/nope", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "404"));
}

TEST(WebRemote, LineProtocolIsNotOnTheLanSurface)
{
    const auto reply = call(request("GET", "/PUMP", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "404"));
}

TEST(WebRemote, QueuesAVoiceJoinForTheConsole)
{
    g_voice_calls = 0;
    const auto reply = call(request("POST", "/api/join?guild=42&channel=7", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_EQ(g_voice_calls, 1);
    EXPECT_EQ(g_voice.kind, dc::presence::VoiceCommand::Kind::join);
    EXPECT_EQ(g_voice.guild_id, "42");
    EXPECT_EQ(g_voice.channel_id, "7");
}

TEST(WebRemote, QueuesADmVoiceJoinWithEmptyGuild)
{
    g_voice_calls = 0;
    const auto reply = call(request("POST", "/api/join?guild=&channel=7", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_EQ(g_voice_calls, 1);
    EXPECT_EQ(g_voice.kind, dc::presence::VoiceCommand::Kind::join);
    EXPECT_EQ(g_voice.guild_id, "");
    EXPECT_EQ(g_voice.channel_id, "7");
}

TEST(WebRemote, EmptyJoinIsIgnored)
{
    g_voice_calls = 0;
    const auto reply = call(request("POST", "/api/join?guild=42", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_voice_calls, 0);
}

TEST(WebRemote, LeaveAndSelfFlagsReachTheVoiceLayer)
{
    g_voice_calls = 0;
    g_flag_calls = 0;
    auto reply = call(request("POST", "/api/leave", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_voice_calls, 1);
    EXPECT_EQ(g_voice.kind, dc::presence::VoiceCommand::Kind::leave);

    reply = call(request("POST", "/api/mute?on=1", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_flag_calls, 1);
    EXPECT_TRUE(g_self.mute);
    EXPECT_FALSE(g_self.deaf);

    reply = call(request("POST", "/api/deafen?on=1", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_flag_calls, 2);
    EXPECT_TRUE(g_self.deaf);
}

TEST(WebRemote, VolumeAndPerPersonGainAreLocalMixLevels)
{
    g_master = 1.0f;
    g_gain = 1.0f;
    g_master_calls = 0;
    g_gain_calls = 0;
    auto reply = call(request("POST", "/api/volume?v=0.35", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_master_calls, 1);
    EXPECT_FLOAT_EQ(g_master, 0.35f);

    reply = call(request("POST", "/api/gain?user=12345&v=0", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_gain_calls, 1);
    EXPECT_EQ(g_user_gain, "12345");
    EXPECT_FLOAT_EQ(g_gain, 0.0f);

    // A missing value must not silently mute somebody.
    g_gain_calls = 0;
    reply = call(request("POST", "/api/gain?user=12345", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_EQ(g_gain_calls, 0);
}

TEST(WebRemote, ChannelsCarryPeopleAndLevels)
{
    g_directory = dc::presence::DirectorySnapshot{};
    g_directory.ready = true;
    g_directory.current_guild = "42";
    g_directory.current_channel = "7";
    dc::presence::DirectoryGuild guild;
    guild.id = "42";
    guild.name = "Test Server";
    dc::presence::DirectoryChannel channel;
    channel.id = "7";
    channel.name = "Lounge";
    dc::presence::DirectoryPerson person;
    person.id = "1";
    person.name = "Ana";
    person.mute = true;
    person.streaming = true;
    channel.people.push_back(person);
    guild.channels.push_back(channel);
    g_directory.guilds.push_back(guild);
    g_gain = 0.5f;

    const auto reply = call(request("GET", "/api/channels?guild=42", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled) << reply.text;
    EXPECT_TRUE(has(reply.text, "\"name\":\"Ana\""));
    EXPECT_TRUE(has(reply.text, "\"mute\":true"));
    EXPECT_TRUE(has(reply.text, "\"stream\":true"));
    EXPECT_TRUE(has(reply.text, "\"gain\":0.50"));

    const auto current = call(request("GET", "/api/call", "192.0.2.10:9192"));
    ASSERT_TRUE(current.handled) << current.text;
    EXPECT_TRUE(has(current.text, "\"in_call\":true"));
    EXPECT_TRUE(has(current.text, "\"channel\":\"Lounge\""));
    EXPECT_TRUE(has(current.text, "\"name\":\"Ana\""));
}

TEST(WebRemote, HealthEndpointIncludesSecurityHeadersAndStatus)
{
    gamebase::set_health_provider(mock_health_json);
    const auto page = call(request("GET", "/", "192.0.2.10:9192"));
    ASSERT_TRUE(page.handled);
    EXPECT_TRUE(has(page.text, "Content-Security-Policy:"));
    EXPECT_TRUE(has(page.text, "X-Content-Type-Options: nosniff"));
    EXPECT_TRUE(has(page.text, "X-Frame-Options: DENY"));
    EXPECT_TRUE(has(page.text, "Referrer-Policy: no-referrer"));
    EXPECT_TRUE(has(page.text, "healthBanner"));

    const auto reply = call(request("GET", "/api/health", "192.0.2.10:9192"));
    ASSERT_TRUE(reply.handled);
    EXPECT_TRUE(has(reply.text, "200 OK"));
    EXPECT_TRUE(has(reply.text, "\"backup_version\":\"01.000.036\""));
    EXPECT_TRUE(has(reply.text, "X-Content-Type-Options: nosniff"));
    gamebase::set_health_provider(nullptr);
}

TEST(WebRemote, RecoverEndpointEnforcesConfirmationCallStateAndOrigin)
{
    g_recover_calls = 0;
    g_recover_ok = true;
    g_app_owns_call = false;
    gamebase::set_recover_handler(nullptr);

    // 1. Missing Origin rejected even with confirm=rollback.
    auto r = call(request("POST", "/api/recover?confirm=rollback", "192.0.2.10:9192"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "403"));
    EXPECT_EQ(g_recover_calls, 0);

    // 2. Wrong confirm parameter rejected even with matching Origin.
    r = call(
        request("POST", "/api/recover?confirm=wrong", "192.0.2.10:9192", "http://192.0.2.10:9192"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "403"));

    // 3. Cross-origin rejected before reaching recover.
    r = call(request("POST", "/api/recover?confirm=rollback", "192.0.2.10:9192",
                     "http://192.0.2.10:9192.evil.com"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "403"));

    // 4. Active in-app call blocks rollback (409).
    gamebase::set_recover_handler(mock_recover_handler);
    g_app_owns_call = true;
    r = call(request("POST", "/api/recover?confirm=rollback", "192.0.2.10:9192",
                     "http://192.0.2.10:9192"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "409"));
    EXPECT_EQ(g_recover_calls, 0);

    // 5. Missing handler returns 409 rollback_unavailable.
    g_app_owns_call = false;
    gamebase::set_recover_handler(nullptr);
    r = call(request("POST", "/api/recover?confirm=rollback", "192.0.2.10:9192",
                     "http://192.0.2.10:9192"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "409"));
    EXPECT_TRUE(has(r.text, "rollback_unavailable"));

    // 6. Valid matching Origin + confirm=rollback invokes handler and returns 200.
    gamebase::set_recover_handler(mock_recover_handler);
    r = call(request("POST", "/api/recover?confirm=rollback", "192.0.2.10:9192",
                     "http://192.0.2.10:9192"));
    ASSERT_TRUE(r.handled);
    EXPECT_TRUE(has(r.text, "200 OK"));
    EXPECT_TRUE(has(r.text, "\"rolled_back\":true"));
    EXPECT_EQ(g_recover_calls, 1);

    gamebase::set_recover_handler(nullptr);
    g_app_owns_call = false;
}

TEST(WebRemote, Port9191RejectsPrefixMatchedEvilOriginHost)
{
    g_gamebase_enabled = true;
    const auto evil = call_http_9191(
        request("GET", "/api/status", "127.0.0.1:9191", "http://127.0.0.1:9191.evil.com"));
    EXPECT_TRUE(evil.handled);
    EXPECT_TRUE(has(evil.text, "403"));
    EXPECT_TRUE(has(evil.text, "cross-origin"));

    const auto ok =
        call_http_9191(request("GET", "/api/status", "127.0.0.1:9191", "http://127.0.0.1:9191"));
    EXPECT_TRUE(ok.handled);
    EXPECT_TRUE(has(ok.text, "200 OK"));
    g_gamebase_enabled = false;
}
