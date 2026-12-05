// ps5-discord - Console clock corrected by Discord's HTTP Date header.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/net/utc_clock.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <strings.h>

namespace dc::net
{
namespace
{

std::atomic<std::int64_t> g_offset{0};

// Howard Hinnant's civil-date conversion: days since 1970-01-01.
std::int64_t days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return std::int64_t(era) * 146097 + std::int64_t(doe) - 719468;
}

const char *find_header(const std::string &headers, const char *name)
{
    const size_t name_len = std::strlen(name);
    const char *begin = headers.data();
    const char *end = begin + headers.size();
    const char *line = begin;
    while (line < end)
    {
        const char *eol = static_cast<const char *>(std::memchr(line, '\n', size_t(end - line)));
        const char *stop = eol != nullptr ? eol : end;
        const char *text = line;
        while (text < stop && (*text == ' ' || *text == '\t'))
        {
            ++text;
        }
        // "name:" only at the start of a line; a header never contains spaces
        // before its colon.
        if (size_t(stop - text) > name_len && text[name_len] == ':' &&
            strncasecmp(text, name, name_len) == 0)
        {
            return text + name_len + 1;
        }
        if (eol == nullptr)
        {
            break;
        }
        line = eol + 1;
    }
    return nullptr;
}

} // namespace

bool parse_http_date(const std::string &headers, std::int64_t *epoch_seconds)
{
    const char *value = find_header(headers, "Date");
    if (value == nullptr)
    {
        return false;
    }
    static const char *kMonths[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int day = 0;
    int year = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    char month[8] = {0};
    // "Sun, 06 Nov 1994 08:49:37 GMT" — skip the weekday prefix, which some
    // servers (and HTTP/1.0 boxes) still send.
    const char *comma = std::strchr(value, ',');
    const char *stamp = comma != nullptr ? comma + 1 : value;
    while (*stamp == ' ' || *stamp == '\t')
    {
        ++stamp;
    }
    if (std::sscanf(stamp, "%d %3s %d %d:%d:%d", &day, month, &year, &hour, &minute, &second) != 6)
    {
        return false;
    }
    unsigned m = 0;
    for (unsigned i = 0; i < 12; ++i)
    {
        if (strncasecmp(month, kMonths[i], 3) == 0)
        {
            m = i + 1;
            break;
        }
    }
    if (m == 0 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60 || year < 2020 ||
        year > 2100)
    {
        return false;
    }
    if (epoch_seconds != nullptr)
    {
        *epoch_seconds = days_from_civil(year, m, unsigned(day)) * 86400 + hour * 3600 +
                         minute * 60 + (second == 60 ? 59 : second);
    }
    return true;
}

void sync_utc_from_http_date(const std::string &headers)
{
    std::int64_t server = 0;
    if (!parse_http_date(headers, &server))
    {
        return;
    }
    const std::int64_t local = std::int64_t(std::time(nullptr));
    std::int64_t offset = server - local;
    // A DNS captive portal or a proxy can answer with a Date years off; only
    // trust a correction under a day, which covers clock drift and timezones.
    if (offset > 86400)
    {
        offset = 86400;
    }
    else if (offset < -86400)
    {
        offset = -86400;
    }
    g_offset.store(offset, std::memory_order_relaxed);
}

std::int64_t utc_now_ms()
{
    const std::int64_t local = std::int64_t(std::time(nullptr));
    return (local + g_offset.load(std::memory_order_relaxed)) * 1000;
}

std::int64_t utc_offset_seconds()
{
    return g_offset.load(std::memory_order_relaxed);
}

} // namespace dc::net
