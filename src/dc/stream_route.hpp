// PSCord - Match media assignments to the requested Discord Go Live stream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace dc::presence
{
struct StreamRoute
{
    std::string expected, key, rtc_server, rtc_channel, endpoint, token;

    void request(const std::string &guild, const std::string &channel, const std::string &user)
    {
        *this = {};
        if (!channel.empty() && !user.empty())
            expected = (guild.empty() ? "call:" : "guild:" + guild + ":") + channel + ":" + user;
    }
    bool matches(const std::string &event_key) const
    {
        return !expected.empty() && event_key == expected;
    }
    bool announce(const std::string &event_key, const std::string &server,
                  const std::string &channel)
    {
        if (!matches(event_key))
            return false;
        key = event_key;
        rtc_server = server;
        rtc_channel = channel;
        return true;
    }
    bool assign(const std::string &event_key, const std::string &host,
                const std::string &credential)
    {
        if (!matches(event_key))
            return false;
        endpoint = host;
        token = credential;
        return true;
    }
    bool ready() const
    {
        return !key.empty() && !rtc_server.empty() && !endpoint.empty() && !token.empty();
    }
};
} // namespace dc::presence
