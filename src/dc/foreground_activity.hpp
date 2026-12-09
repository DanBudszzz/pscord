// PSCord - Opt-in activity for this client's own foreground gateway session.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#pragma once

#include <optional>
#include <string>

struct yyjson_val;

namespace dc
{
enum class ActivityFeedback
{
    off,
    waiting,
    private_session,
    occupied,
    pending,
    submitted
};
struct ActivityChange
{
    std::string frame;
    bool sharing = false;
};

class ForegroundActivity
{
  public:
    void ready(yyjson_val *data);
    void sessions(yyjson_val *data);
    void privacy(yyjson_val *settings);
    ActivityChange change(bool opt_in) const;
    ActivityFeedback feedback(bool opt_in) const;
    void delivered(const ActivityChange &change);

  private:
    std::string session_, status_, others_, since_ = "null";
    std::optional<bool> account_allows_;
    bool valid_ = false, advertised_ = false, hidden_ = false;
    bool afk_ = false, occupied_ = false;
    unsigned other_count_ = 0;
};
} // namespace dc
