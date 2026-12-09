// PSCord - On-demand release notes for the installed foreground edition.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <string>

namespace dc::foreground
{

enum class CheckPhase
{
    idle,
    checking,
    current,
    newer,
    failed
};

struct CheckStatus
{
    CheckPhase phase = CheckPhase::idle;
    std::string message;
    std::string release_page; // Phone QR destination; populated only for a verified newer release.
};

class ReleaseCheck
{
  public:
    static ReleaseCheck &instance();

    // Both inputs come from the installed package. Configuration performs no network I/O.
    void configure(const std::string &installed_content_version,
                   const std::string &edition_manifest_json);
    // False if unconfigured, already checking, cooling down or unable to start the worker.
    bool request();
    CheckStatus status() const;

  private:
    friend struct ReleaseCheckFixture; // Isolated checker lifetimes and cooldowns in host tests.
    ReleaseCheck() = default;
    ~ReleaseCheck();
    void run();

    mutable std::mutex lock_;
    std::condition_variable wake_;
    CheckStatus status_;
    std::string installed_tag_;
    std::chrono::steady_clock::time_point next_request_ =
        std::chrono::steady_clock::time_point::min();
    pthread_t worker_{};
    bool started_ = false;
    bool busy_ = false;
    bool stopping_ = false;
    std::atomic<bool> cancelled_{false};
};

} // namespace dc::foreground
