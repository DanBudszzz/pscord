// ps5-discord - Shared Discord voice, direct-call, and daemon IPC protocol helpers.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace dc
{

// Formats an OP 4 Voice State Update payload. Direct (DM / group DM) calls
// carry null for guild_id; leaving any call carries null for channel_id.
inline std::string voice_state_op4_json(const std::string &guild_id, const std::string &channel_id,
                                        bool self_mute, bool self_deaf)
{
    std::string out = "{\"op\":4,\"d\":{\"guild_id\":";
    if (guild_id.empty())
    {
        out += "null";
    }
    else
    {
        out += '"';
        out += guild_id;
        out += '"';
    }
    out += ",\"channel_id\":";
    if (channel_id.empty())
    {
        out += "null";
    }
    else
    {
        out += '"';
        out += channel_id;
        out += '"';
    }
    out += ",\"self_mute\":";
    out += (self_mute ? "true" : "false");
    out += ",\"self_deaf\":";
    out += (self_deaf ? "true" : "false");
    out += "}}";
    return out;
}

// Matches a VOICE_SERVER_UPDATE dispatch against the active voice join target.
// Guild calls carry guild_id; DM calls carry null guild_id and match channel_id.
inline bool voice_server_matches(const std::string &wanted_guild, const std::string &wanted_channel,
                                 const std::string &event_guild, const std::string &event_channel)
{
    if (!wanted_guild.empty())
    {
        return event_guild == wanted_guild;
    }
    return !wanted_channel.empty() && event_guild.empty() && event_channel == wanted_channel;
}

// Discord Voice Gateway OP 0 IDENTIFY expects guild_id for server channels
// and channel_id as server_id for DM / group DM calls.
inline std::string voice_identify_server_id(const std::string &guild_id,
                                            const std::string &channel_id)
{
    return guild_id.empty() ? channel_id : guild_id;
}

// Line-oriented loopback IPC uses whitespace-delimited tokens; "-" encodes an
// empty guild_id (DM call).
inline std::string bg_encode_guild(const std::string &guild_id)
{
    return guild_id.empty() ? std::string("-") : guild_id;
}

inline std::string bg_decode_guild(const std::string &wire)
{
    return wire == "-" ? std::string() : wire;
}

// OP 18 STREAM_CREATE type field: "guild" for server voice, "call" for DM calls.
inline const char *stream_create_type(const std::string &guild_id)
{
    return guild_id.empty() ? "call" : "guild";
}

} // namespace dc
