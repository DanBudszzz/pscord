// PSCord - system toast payload for sceNotificationSend.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// The daemon raises a toast when Go Live changes state; it is the only
// feedback while a game covers the screen. Building the JSON is pure so a
// missing brace or an unescaped quote is caught by a host test, not by a
// silent refusal on the console.
#pragma once

#include <cstddef>
#include <cstdio>
#include <string>

namespace hui::ps5
{

inline std::string toast_escape(const char *text, std::size_t limit = 160)
{
    std::string out;
    if (!text)
    {
        return out;
    }
    for (const char *p = text; *p && out.size() < limit; ++p)
    {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == '"' || c == '\\')
        {
            out.push_back('\\');
            out.push_back(char(c));
        }
        else if (c < 0x20)
        {
            out.push_back(' ');
        }
        else
        {
            out.push_back(char(c));
        }
    }
    return out;
}

// InteractiveToastTemplateB, the template the SDK's notify sample uses.
// `stamp` is ISO-8601 UTC and `id` must differ between toasts or the system
// coalesces them.
inline std::string toast_payload(const std::string &message, const std::string &detail,
                                 const char *stamp, unsigned id)
{
    // Escape here so a caller cannot forget it.
    const std::string body = toast_escape(message.c_str());
    const std::string sub = toast_escape(detail.c_str());
    char out[1400];
    const int n = std::snprintf(
        out, sizeof out,
        "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\","
        "\"channelType\":\"Downloads\",\"useCaseId\":\"IDC\","
        "\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,"
        "\"viewData\":{\"icon\":{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}},"
        "\"message\":{\"body\":\"%s\"},\"subMessage\":{\"body\":\"%s\"},\"actions\":[]},"
        "\"platformViews\":{\"previewDisabled\":{\"viewData\":{"
        "\"icon\":{\"type\":\"Predefined\",\"parameters\":{\"icon\":\"download\"}},"
        "\"message\":{\"body\":\"%s\"}}}}},"
        "\"createdDateTime\":\"%s\",\"localNotificationId\":\"%u\"}",
        body.c_str(), sub.c_str(), body.c_str(), stamp, id);
    if (n <= 0 || n >= int(sizeof out))
    {
        return {};
    }
    return std::string(out, std::size_t(n));
}

} // namespace hui::ps5
