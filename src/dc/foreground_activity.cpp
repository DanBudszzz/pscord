// PSCord - Reconcile one application activity without touching other devices' presence.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "dc/foreground_activity.hpp"
#include "third_party/yyjson/yyjson.h"

#include <cstdlib>
#include <string_view>

namespace dc
{
namespace
{
std::string_view field(yyjson_val *v, const char *key)
{
    const auto *s = yyjson_get_str(yyjson_obj_get(v, key));
    return s ? s : "";
}

bool is_app_activity(yyjson_val *v)
{
    auto *type = yyjson_obj_get(v, "type");
    return yyjson_is_int(type) && yyjson_get_int(type) == 0 && field(v, "name") == "PSCord";
}
} // namespace

void ForegroundActivity::ready(yyjson_val *d)
{
    *this = ForegroundActivity{};
    session_ = field(d, "session_id");
    privacy(yyjson_obj_get(d, "user_settings"));
    sessions(yyjson_obj_get(d, "sessions"));
}

void ForegroundActivity::privacy(yyjson_val *settings)
{
    if (auto *v = yyjson_obj_get(settings, "show_current_game"))
        account_allows_ =
            yyjson_is_bool(v) ? std::optional<bool>(yyjson_get_bool(v)) : std::nullopt;
}

void ForegroundActivity::sessions(yyjson_val *arr)
{
    valid_ = false;
    others_.clear();
    if (session_.empty() || !yyjson_is_arr(arr))
        return;
    size_t i, n;
    yyjson_val *row;
    yyjson_arr_foreach(arr, i, n, row)
    {
        if (field(row, "session_id") != session_)
            continue;
        status_ = field(row, "status");
        if (status_ != "online" && status_ != "idle" && status_ != "dnd" &&
            status_ != "invisible" && status_ != "offline")
            return;
        auto *activities = yyjson_obj_get(row, "activities");
        if (!yyjson_is_arr(activities) || yyjson_arr_size(activities) > 5)
            return;
        // Hidden activities never become visible entries in an outgoing update.
        auto *hidden = yyjson_obj_get(row, "hidden_activities");
        if (hidden && !yyjson_is_arr(hidden))
            return;
        hidden_ = yyjson_arr_size(hidden) != 0;
        afk_ = yyjson_get_bool(yyjson_obj_get(row, "afk"));
        auto *since = yyjson_obj_get(row, "since");
        since_ = yyjson_is_uint(since) ? std::to_string(yyjson_get_uint(since)) : "null";
        occupied_ = false;
        other_count_ = 0;
        size_t j, m;
        yyjson_val *a;
        yyjson_arr_foreach(activities, j, m, a)
        {
            if (!yyjson_is_obj(a) || yyjson_obj_get(a, "secrets"))
                return;
            if (is_app_activity(a))
            {
                if (advertised_)
                    continue;
                occupied_ = true; // A pre-existing entry isn't ours to take over or clear.
            }
            // An OP 3 replaces the list for this session. Preserve its other visible
            // activities; none of this is logged, persisted, or copied from another session.
            size_t len = 0;
            char *encoded = yyjson_val_write(a, 0, &len);
            if (!encoded)
                return;
            const bool fits = len <= 4096 && others_.size() + len + 1 <= 8192;
            if (fits)
            {
                if (other_count_++)
                    others_ += ',';
                others_.append(encoded, len);
            }
            std::free(encoded);
            if (!fits)
                return;
        }
        valid_ = true;
        return;
    }
}

ActivityChange ForegroundActivity::change(bool opt_in) const
{
    if (!valid_)
        return {};
    const auto state = feedback(opt_in);
    const bool show = state == ActivityFeedback::pending || state == ActivityFeedback::submitted;
    if (show == advertised_)
        return {};
    std::string activities = others_;
    if (show)
    {
        if (!activities.empty())
            activities += ',';
        activities += R"({"name":"PSCord","type":0})";
    }
    return {"{\"op\":3,\"d\":{\"status\":\"" + status_ + "\",\"since\":" + since_ +
                ",\"afk\":" + (afk_ ? "true" : "false") + ",\"activities\":[" + activities + "]}}",
            show};
}

ActivityFeedback ForegroundActivity::feedback(bool opt_in) const
{
    if (!opt_in)
        return ActivityFeedback::off;
    if (!account_allows_.has_value())
        return ActivityFeedback::waiting;
    if (!*account_allows_)
        return ActivityFeedback::private_session;
    if (!valid_)
        return ActivityFeedback::waiting;
    if (hidden_ || status_ == "invisible" || status_ == "offline")
        return ActivityFeedback::private_session;
    if (occupied_ || other_count_ >= 5)
        return ActivityFeedback::occupied;
    return advertised_ ? ActivityFeedback::submitted : ActivityFeedback::pending;
}

void ForegroundActivity::delivered(const ActivityChange &change)
{
    if (!change.frame.empty())
        advertised_ = change.sharing;
}
} // namespace dc
