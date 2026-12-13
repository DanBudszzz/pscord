// PSCord - SHA-256 and Ed25519 verification helpers built on OpenSSL EVP.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace hui::health::crypto
{

// Lowercase hex SHA-256 helpers; sha256_file returns "" if unreadable.
std::string sha256_bytes(const void *data, std::size_t len);
std::string sha256_file(const std::string &path);

std::string hex_encode(const std::uint8_t *in, std::size_t len);
bool hex_decode(std::string_view hex, std::uint8_t *out, std::size_t out_len);

// Returns true when at least one byte of pubkey is non-zero.
bool pubkey_is_configured(const std::uint8_t pubkey[32]);

// Strict RFC 8032 Ed25519 signature verification via OpenSSL EVP.
// An all-zero pubkey always returns false so unconfigured keys cannot pass.
bool ed25519_verify(const std::uint8_t pubkey[32], const void *msg, std::size_t msg_len,
                    const std::uint8_t sig[64]);
bool ed25519_verify_hex(const std::uint8_t pubkey[32], std::string_view msg,
                        std::string_view sig_hex);

} // namespace hui::health::crypto
