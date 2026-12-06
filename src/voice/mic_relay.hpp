// ps5-discord - Microphone PCM handed over from the app to the daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace voice
{

// A payload has no application identity, so sceAudioInOpen refuses it even for
// the foreground user. While the app runs it opens the microphone itself and
// streams PCM here over the local control port; the daemon's encoder consumes
// the same 20 ms frames the in-app engine would have produced.
class MicRelay
{
  public:
    static MicRelay &instance()
    {
        static MicRelay relay;
        return relay;
    }

    // Registers the app connection and returns its generation. A reconnect
    // replaces the previous stream; a stale reader must not detach the new one.
    unsigned attach(int rate)
    {
        std::lock_guard<std::mutex> hold(lock_);
        rate_ = rate == 16000 || rate == 48000 ? rate : 48000;
        active_ = true;
        samples_.clear();
        return ++generation_;
    }

    void detach(unsigned generation)
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (generation == generation_)
        {
            active_ = false;
            samples_.clear();
        }
    }

    bool active() const
    {
        std::lock_guard<std::mutex> hold(lock_);
        return active_;
    }

    int rate() const
    {
        std::lock_guard<std::mutex> hold(lock_);
        return rate_;
    }

    void push(const int16_t *samples, size_t count)
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (!active_ || count == 0)
        {
            return;
        }
        samples_.insert(samples_.end(), samples, samples + count);
        // Keep at most a second: a consumer that stopped (voice reconnecting)
        // must not grow the payload's heap or replay stale speech much later.
        while (samples_.size() > size_t(rate_))
        {
            samples_.pop_front();
        }
    }

    // Discards what was captured while no voice connection was consuming it.
    void reset()
    {
        std::lock_guard<std::mutex> hold(lock_);
        samples_.clear();
    }

    // Takes up to count samples; false when fewer than count are waiting.
    bool pop(size_t count, std::vector<int16_t> &out)
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (!active_ || samples_.size() < count)
        {
            return false;
        }
        out.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            out[i] = samples_.front();
            samples_.pop_front();
        }
        return true;
    }

  private:
    mutable std::mutex lock_;
    std::deque<int16_t> samples_;
    int rate_ = 48000;
    bool active_ = false;
    unsigned generation_ = 0;
};

} // namespace voice
