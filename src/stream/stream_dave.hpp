// ps5-discord - DAVE end-to-end encryption for the Go Live stream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// A streamer is a voice member too: the SFU speaks DAVE for the whole call, so
// the frames we push must be encrypted for the same MLS group as the speaker's
// audio. This is the send half of libdave's session manager (no decryptors:
// nobody sends us media on this connection), following the fork's
// stream_dave.c (MIT, Copyright (c) 2026 geodox) on top of the same C++ API
// PSCord's voice engine already uses.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dc::stream
{

class StreamDave
{
  public:
    StreamDave();
    ~StreamDave();
    StreamDave(const StreamDave &) = delete;
    StreamDave &operator=(const StreamDave &) = delete;

    // (Re)initialises the MLS group for a stream. Returns the key package to
    // send as op 26, which is empty when the channel is not encrypted (v0).
    std::vector<std::uint8_t> init(int version, std::uint64_t group_id,
                                   const std::string &self_user_id, std::uint32_t video_ssrc,
                                   std::uint32_t audio_ssrc);

    // Outcome of a commit/welcome frame, matching the voice gateway's
    // op 29/30 semantics: `ready` means answer with op 23 (transition ack),
    // `invalid` means the group must be re-initialised.
    struct Transition
    {
        std::uint16_t id = 0;
        bool ready = false;
        bool invalid = false;
    };

    void add_user(const std::string &user_id);
    void remove_user(const std::string &user_id);
    void set_external_sender(const std::uint8_t *data, std::size_t len);
    std::vector<std::uint8_t> proposals(const std::uint8_t *data, std::size_t len);
    Transition on_commit(const std::uint8_t *data, std::size_t len);
    Transition on_welcome(const std::uint8_t *data, std::size_t len);
    // Op 21: true when the gateway must be told the transition is ready (op 23).
    bool prepare_transition(std::uint16_t id, int version);
    void execute_transition(std::uint16_t id);
    std::vector<std::uint8_t> prepare_epoch(int epoch, int version);
    // Encrypts one media frame; the RTP/SRTP layers wrap the result afterwards.
    std::vector<std::uint8_t> encrypt(bool video, std::uint32_t ssrc, const std::uint8_t *frame,
                                      std::size_t len);
    int active_version() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dc::stream
