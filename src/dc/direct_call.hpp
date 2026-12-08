// PSCord - One-to-one call invitations and private voice routing.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace dc
{

struct DirectCall
{
    std::string message; // Discord's ID for this particular call, not the DM channel ID.
    bool ringing_me = false;
    bool ringing_peer = false;
    bool dismissed = false;

    void sync(const std::string &id, bool to_me, bool to_peer)
    {
        if (message != id || !to_me)
            dismissed = false;
        message = id;
        ringing_me = to_me;
        ringing_peer = to_peer;
    }

    bool incoming() const
    {
        return !message.empty() && ringing_me && !dismissed;
    }
};

inline bool voice_server_matches(const std::string &guild, const std::string &channel,
                                 const std::string &event_guild, const std::string &event_channel)
{
    // Two DMs both have a null guild. A delayed token for the first must never
    // be applied to the second, even if the session and server arrive out of order.
    return !channel.empty() && guild == event_guild && (!guild.empty() || channel == event_channel);
}

} // namespace dc
