// PSCord - Bound the DAVE output for a complete H.264 access unit or Opus packet.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include "stream/stream_session.hpp"

#include <algorithm>
#include <dave/dave_interfaces.h>
#include <limits>
#include <vector>

namespace dc::stream
{
inline std::vector<std::uint8_t> protect_frame(discord::dave::IEncryptor &enc, bool video,
                                               std::uint32_t ssrc, const std::uint8_t *data,
                                               std::size_t len)
{
    if (!data || !len || len > kMaxEncodedFrameBytes)
        return {};
    namespace dave = discord::dave;
    const auto media = video ? dave::MediaType::Video : dave::MediaType::Audio;
    // WebRTC normalizes short Annex-B prefixes to four bytes. A complete picture can contain
    // many slices; the trailing DAVE metadata describes their clear ranges. Its wire length is
    // one byte. Bound both contributions without scanning the frame a second time.
    constexpr auto max_trailer = std::numeric_limits<std::uint8_t>::max();
    const auto bound = len + (video ? len / 3 : 0) + max_trailer;
    std::vector<std::uint8_t> out(std::max(bound, enc.GetMaxCiphertextByteSize(media, len)));
    std::size_t written = 0;
    if (enc.Encrypt(media, ssrc, {data, len}, dave::MakeArrayView(out), &written) !=
            dave::IEncryptor::Success ||
        written == 0 || written > out.size())
        return {};
    out.resize(written);
    return out;
}
} // namespace dc::stream
