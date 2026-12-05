// ps5-discord - SRTP framing for Go Live (aead_aes256_gcm_rtpsize shape).
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/srtp_frame.hpp"

#include <cstring>

namespace dc::stream
{
namespace
{

constexpr std::size_t kTagBytes = 16;
constexpr std::size_t kCounterBytes = 4;

void put_be32(std::uint8_t *p, std::uint32_t v)
{
    p[0] = std::uint8_t(v >> 24);
    p[1] = std::uint8_t(v >> 16);
    p[2] = std::uint8_t(v >> 8);
    p[3] = std::uint8_t(v);
}

} // namespace

RtpSealer::RtpSealer(SealFn cipher) : cipher_(cipher)
{
}

void RtpSealer::set_key(const std::uint8_t *key)
{
    std::lock_guard<std::mutex> hold(mu_);
    if (key == nullptr)
    {
        has_key_ = false;
        return;
    }
    std::memcpy(key_, key, sizeof(key_));
    has_key_ = true;
    counter_ = 0;
}

std::vector<std::uint8_t> RtpSealer::seal(const std::uint8_t *header, std::size_t header_len,
                                          const std::uint8_t *payload, std::size_t payload_len)
{
    std::lock_guard<std::mutex> hold(mu_);
    if (!has_key_ || cipher_ == nullptr || header == nullptr || payload == nullptr)
    {
        return {};
    }

    const std::uint32_t counter = ++counter_;
    std::uint8_t nonce[24] = {};
    put_be32(nonce, counter);

    std::vector<std::uint8_t> packet(header_len + payload_len + kTagBytes + kCounterBytes);
    std::memcpy(packet.data(), header, header_len);
    std::size_t sealed = 0;
    if (!cipher_(packet.data() + header_len, &sealed, payload, payload_len, header, header_len,
                 nonce, key_))
    {
        return {};
    }
    put_be32(packet.data() + header_len + sealed, counter);
    packet.resize(header_len + sealed + kCounterBytes);
    return packet;
}

} // namespace dc::stream
