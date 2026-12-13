// PSCord - Maintainer Ed25519 public key for signed firmware profiles and OTA bundles.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace hui::health
{

// Generated Ed25519 maintainer public key (private seed kept offline in ~/.secrets).
// Unconfigured all-zero keys are refused fail-closed by crypto::ed25519_verify().
inline constexpr std::uint8_t kMaintainerEd25519PubKey[32] = {
    0x85, 0x1b, 0x77, 0x09, 0x9f, 0x7a, 0x5f, 0x2b, 0xf5, 0x75, 0x2a, 0xa8, 0x72, 0xda, 0xe2, 0x1a,
    0xfd, 0x90, 0xc6, 0xd5, 0xe7, 0xdb, 0x9d, 0x3a, 0x15, 0x02, 0x9f, 0x73, 0x5f, 0xb1, 0xc7, 0xc0,
};

} // namespace hui::health
