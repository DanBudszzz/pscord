// PSCord - Capabilities selected by the package target, shared by input and UI.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

namespace dc::edition
{
#ifdef PSCORD_FOREGROUND_ONLY
inline constexpr bool foreground = true;
#else
inline constexpr bool foreground = false;
#endif
} // namespace dc::edition
