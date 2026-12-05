// ps5-discord - HTTP Date parsing and the corrected UTC clock.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/net/utc_clock.hpp"

#include <ctime>

#include <gtest/gtest.h>

TEST(UtcClock, ParsesImfFixdate)
{
    std::int64_t epoch = 0;
    ASSERT_TRUE(dc::net::parse_http_date("HTTP/1.1 101 Switching Protocols\r\n"
                                         "Date: Sun, 06 Dec 2026 08:49:37 GMT\r\n"
                                         "Server: cloudflare\r\n\r\n",
                                         &epoch));
    std::tm tm{};
    tm.tm_year = 126;
    tm.tm_mon = 11;
    tm.tm_mday = 6;
    tm.tm_hour = 8;
    tm.tm_min = 49;
    tm.tm_sec = 37;
    EXPECT_EQ(epoch, std::int64_t(timegm(&tm)));
}

TEST(UtcClock, IgnoresOtherHeadersAndGarbage)
{
    std::int64_t epoch = 0;
    EXPECT_FALSE(dc::net::parse_http_date("HTTP/1.1 200 OK\r\n\r\n", &epoch));
    EXPECT_FALSE(dc::net::parse_http_date("Date: not a date\r\n", &epoch));
    EXPECT_FALSE(dc::net::parse_http_date("Date: Sun, 06 Nov 1806 08:49:37 GMT\r\n", &epoch));
}

TEST(UtcClock, AppliesTheLearnedOffset)
{
    const std::int64_t before = dc::net::utc_now_ms();
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char stamp[64];
    std::strftime(stamp, sizeof(stamp), "Date: %a, %d %b %Y %H:%M:%S GMT\r\n", &tm);
    dc::net::sync_utc_from_http_date(stamp);
    EXPECT_LE(dc::net::utc_offset_seconds(), 86400);
    EXPECT_GE(dc::net::utc_offset_seconds(), -86400);
    const std::int64_t after = dc::net::utc_now_ms();
    EXPECT_NEAR(double(after - before), double(dc::net::utc_offset_seconds()) * 1000.0, 3000.0);
}
