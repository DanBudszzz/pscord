// ps5-discord - English interface text.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// The app is English-only. T() marks text that may need formatting or a
// translation later; today it returns the string unchanged.

#pragma once

#include <string>

namespace i18n
{

const char *T(const char *text);
// T(text) with its first "%s" replaced by arg.
std::string T(const char *text, const std::string &arg);

const char *month_name(int month); // 0 = January
const char *weekday_name(int day); // 0 = Sunday

} // namespace i18n
