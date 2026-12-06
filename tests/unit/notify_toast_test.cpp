// PSCord - Host tests for the system toast payload.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// A toast that is not valid JSON is refused silently on the console, and the
// schema has enough braces that a typo is easy. These tests pin the shape, the
// escaping and the size guard.

#include "platform/ps5/notify_toast.hpp"

#include <cstddef>
#include <string>

#include <gtest/gtest.h>

namespace
{

bool balanced(const std::string &text)
{
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char c : text)
    {
        if (in_string)
        {
            if (escaped)
            {
                escaped = false;
            }
            else if (c == '\\')
            {
                escaped = true;
            }
            else if (c == '"')
            {
                in_string = false;
            }
            continue;
        }
        if (c == '"')
        {
            in_string = true;
        }
        else if (c == '{' || c == '[')
        {
            ++depth;
        }
        else if (c == '}' || c == ']')
        {
            if (--depth < 0)
            {
                return false;
            }
        }
    }
    return depth == 0 && !in_string;
}

bool has(const std::string &text, const char *needle)
{
    return text.find(needle) != std::string::npos;
}

} // namespace

TEST(ToastPayload, BuildsABalancedInteractiveToast)
{
    const std::string json = hui::ps5::toast_payload("PSCord", "You are live on Discord",
                                                     "2026-12-06T00:00:00.000Z", 12345u);
    ASSERT_FALSE(json.empty());
    EXPECT_TRUE(balanced(json));
    EXPECT_TRUE(has(json, "\"viewTemplateType\":\"InteractiveToastTemplateB\""));
    EXPECT_TRUE(has(json, "\"message\":{\"body\":\"PSCord\"}"));
    EXPECT_TRUE(has(json, "\"subMessage\":{\"body\":\"You are live on Discord\"}"));
    EXPECT_TRUE(has(json, "\"localNotificationId\":\"12345\""));
    EXPECT_EQ(json.front(), '{');
    EXPECT_EQ(json.back(), '}');
}

TEST(ToastPayload, EscapesQuotesAndBackslashes)
{
    const std::string json =
        hui::ps5::toast_payload("a\"b\\c", "line\nbreak", "2026-12-06T00:00:00.000Z", 1u);
    ASSERT_FALSE(json.empty());
    EXPECT_TRUE(balanced(json));
    EXPECT_TRUE(has(json, "a\\\"b\\\\c"));
    // A raw newline inside a JSON string would be invalid; it becomes a space.
    EXPECT_TRUE(has(json, "line break"));
}

TEST(ToastPayload, GivesEveryToastItsOwnId)
{
    const auto first = hui::ps5::toast_payload("PSCord", "one", "2026-12-06T00:00:00.000Z", 7u);
    const auto second = hui::ps5::toast_payload("PSCord", "two", "2026-12-06T00:00:00.000Z", 8u);
    EXPECT_NE(first, second);
}

TEST(ToastPayload, CapsLongBodiesInsteadOfTruncatingTheJson)
{
    const std::string huge(2000, 'x');
    const std::string json = hui::ps5::toast_payload(huge, huge, "2026-12-06T00:00:00.000Z", 1u);
    ASSERT_FALSE(json.empty());
    EXPECT_TRUE(balanced(json));
    EXPECT_LT(json.size(), 1200u);
}
