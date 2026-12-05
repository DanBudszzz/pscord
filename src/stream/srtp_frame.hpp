// ps5-discord - SRTP framing for Go Live (aead_aes256_gcm_rtpsize shape).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Discord's RTP profile authenticates the 12-byte RTP header as associated
// data and appends the packet's 4-byte big-endian counter after the GCM tag.
// The 12-byte (AES-GCM) or 24-byte (XChaCha20) nonce carries that same counter
// in its first four bytes. The cipher itself is injected so this framing can be
// tested without a crypto library; the daemon passes libsodium's AEAD.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace dc::stream
{

// Encrypts `plain` with `key` under `nonce`, authenticating `ad`. Returns false
// on failure; *out_len receives the ciphertext plus tag length.
using SealFn = bool (*)(std::uint8_t *out, std::size_t *out_len, const std::uint8_t *plain,
                        std::size_t len, const std::uint8_t *ad, std::size_t ad_len,
                        const std::uint8_t *nonce, const std::uint8_t *key);

class RtpSealer
{
  public:
    explicit RtpSealer(SealFn cipher = nullptr);

    // Installs the 32-byte SESSION_DESCRIPTION secret. Until then seal() fails.
    void set_key(const std::uint8_t *key);
    void set_cipher(SealFn cipher)
    {
        std::lock_guard<std::mutex> hold(mu_);
        cipher_ = cipher;
    }

    // Returns the datagram to send (header, sealed payload, counter), or an
    // empty vector when no key or cipher is installed.
    std::vector<std::uint8_t> seal(const std::uint8_t *header, std::size_t header_len,
                                   const std::uint8_t *payload, std::size_t payload_len);

  private:
    std::mutex mu_;
    SealFn cipher_;
    bool has_key_ = false;
    std::uint8_t key_[32] = {};
    std::uint32_t counter_ = 0;
};

} // namespace dc::stream
