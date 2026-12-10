// PSCord - Render-thread decisions for the latest Go Live picture.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "gfx/draw_list.hpp"
#include "stream/watch_session.hpp"

#include <algorithm>

namespace hui::concepts::discord
{
class WatchTexturePlan
{
  public:
    enum class Action
    {
        none,
        clear,
        allocate,
        update
    };

    Action sync(const dc::stream::WatchSnapshot &watch)
    {
        if (seen_ && watch.revision == revision_)
            return Action::none;
        seen_ = true;
        revision_ = watch.revision;
        const auto &frame = watch.frame;
        if (watch.phase != dc::stream::WatchPhase::playing || watch.paused || !frame ||
            frame->width <= 0 || frame->height <= 0 || frame->width > 4096 ||
            frame->height > 4096 ||
            frame->rgba.size() != std::size_t(frame->width) * frame->height * 4)
        {
            const bool had_picture = width_ > 0;
            width_ = height_ = 0;
            return had_picture ? Action::clear : Action::none;
        }
        const bool resize = width_ != frame->width || height_ != frame->height;
        width_ = frame->width;
        height_ = frame->height;
        return resize ? Action::allocate : Action::update;
    }

    gfx::Rect fit(gfx::Rect area) const
    {
        if (!width_ || !height_ || area.w <= 0 || area.h <= 0)
            return {};
        const float scale = std::min(area.w / float(width_), area.h / float(height_));
        const float w = float(width_) * scale, h = float(height_) * scale;
        return {area.x + (area.w - w) * 0.5f, area.y + (area.h - h) * 0.5f, w, h};
    }

  private:
    std::uint64_t revision_ = 0;
    int width_ = 0, height_ = 0;
    bool seen_ = false;
};
} // namespace hui::concepts::discord
