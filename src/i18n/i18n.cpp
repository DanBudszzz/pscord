// ps5-discord - English interface text.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "i18n/i18n.hpp"

namespace i18n
{
namespace
{

constexpr const char *kMonths[12] = {"January",   "February", "March",    "April",
                                     "May",       "June",     "July",     "August",
                                     "September", "October",  "November", "December"};
constexpr const char *kWeekdays[7] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                      "Thursday", "Friday", "Saturday"};

} // namespace

const char *T(const char *text)
{
    return text ? text : "";
}

std::string T(const char *text, const std::string &arg)
{
    std::string out = text ? text : "";
    const size_t at = out.find("%s");
    if (at != std::string::npos)
        out.replace(at, 2, arg);
    return out;
}

const char *month_name(int month)
{
    return kMonths[month % 12];
}

const char *weekday_name(int day)
{
    return kWeekdays[day % 7];
}

} // namespace i18n
