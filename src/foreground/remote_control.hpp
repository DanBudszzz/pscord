// PSCord - The authenticated phone's fixed foreground voice actions.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace dc::foreground
{
// Owned by one socket worker. Only a projection of the local snapshot survives a request.
class RemoteControl
{
  public:
    explicit RemoteControl(std::shared_ptr<std::atomic<bool>> lease);
    bool bind_account();
    // Empty means the pairing or its signed-in session is gone: close without disclosing state.
    std::string reply(std::string_view request);

  private:
    const std::shared_ptr<std::atomic<bool>> lease_;
    std::string account_;
    uint64_t generation_ = 0;
    uint64_t revision_ = 0;
    std::string current_call_;
};
} // namespace dc::foreground
