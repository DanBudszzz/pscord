// ps5-discord - DAVE end-to-end encryption for the Go Live stream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Go Live is a separate DAVE media session with its own MLS group. Both H.264
// and stream audio use the sender's key from that group. The MLS transition
// manager supports publishing and receive-only subscriptions, following the fork's
// stream_dave.c (MIT, Copyright (c) 2026 geodox) on top of the same C++ API
// PSCord's voice engine already uses.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace discord::dave
{
class IKeyRatchet;
}

namespace dc::stream
{

class StreamDave
{
  public:
    StreamDave();
    ~StreamDave();
    StreamDave(const StreamDave &) = delete;
    StreamDave &operator=(const StreamDave &) = delete;

    static int max_version();

    // Initializes one media connection. Returns the op 26 key package for a
    // nonzero version; media stays blocked until an epoch is activated.
    std::vector<std::uint8_t> init(int version, std::uint64_t group_id,
                                   const std::string &self_user_id, std::uint32_t video_ssrc,
                                   std::uint32_t audio_ssrc);
    std::vector<std::uint8_t> init_viewer(int version, std::uint64_t group_id,
                                          const std::string &self_user_id,
                                          const std::string &publisher);
    // Only populated for a viewer after the matching MLS transition executes.
    std::unique_ptr<discord::dave::IKeyRatchet> take_viewer_ratchet();

    enum class Change
    {
        ignored,
        ready,   // Acknowledge preparation (op 23), without switching the sender.
        active,  // The send format/key changed; request a new keyframe.
        waiting, // No active sender key; the stream has to wait for MLS.
        invalid  // Report op 31 and send a fresh key package.
    };

    struct Transition
    {
        std::uint16_t id = 0;
        Change change = Change::ignored;
    };

    void add_user(const std::string &user_id);
    void remove_user(const std::string &user_id);
    void set_external_sender(const std::uint8_t *data, std::size_t len);
    std::vector<std::uint8_t> proposals(const std::uint8_t *data, std::size_t len);
    Transition on_commit(const std::uint8_t *data, std::size_t len);
    Transition on_welcome(const std::uint8_t *data, std::size_t len);
    Transition prepare_transition(std::uint16_t id, int version);
    Transition execute_transition(std::uint16_t id);
    std::vector<std::uint8_t> prepare_epoch(std::uint64_t epoch, int version);
    std::vector<std::uint8_t> recover();
    // Returns no frame when encryption was negotiated but no epoch is active.
    std::vector<std::uint8_t> encrypt(bool video, std::uint32_t ssrc, const std::uint8_t *frame,
                                      std::size_t len);
    int active_version() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dc::stream
