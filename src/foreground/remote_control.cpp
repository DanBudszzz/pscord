// PSCord - Project only voice controls and visible ordinary server rooms onto the phone.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef PSCORD_FOREGROUND_ONLY
#include "foreground/remote_control.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <utility>

#include "dc/client.hpp"
#include "third_party/yyjson/yyjson.h"
#include "voice/engine.hpp"

namespace dc::foreground
{
namespace
{
constexpr auto kFresh = std::numeric_limits<uint64_t>::max();
constexpr int kPageSize = 8;
constexpr size_t kNameBytes = 64;
constexpr char kInvalid[] = R"({"error":"Unsupported voice action."})";
constexpr char kOk[] = R"({"ok":true})";

bool number(std::string_view input, int maximum, int &out)
{
    if (input.empty() || (input.size() > 1 && input.front() == '0') || input.front() < '0' ||
        input.front() > '9')
        return false;
    const auto result = std::from_chars(input.data(), input.data() + input.size(), out);
    return result.ec == std::errc{} && result.ptr == input.data() + input.size() && out <= maximum;
}

bool snowflake(std::string_view id)
{
    return !id.empty() && id.size() <= 20 && id.front() != '0' &&
           id.find_first_not_of("0123456789") == std::string_view::npos;
}

bool visible_room(const Snapshot &snap, std::string_view guild_id, std::string_view channel_id)
{
    for (const auto &guild : snap.guilds)
        if (guild.id == guild_id)
            return std::any_of(guild.channels.begin(), guild.channels.end(), [&](const Channel &ch)
                               { return ch.type == 2 && ch.id == channel_id; });
    return false;
}

const char *phase_name(voice::Phase phase)
{
    switch (phase)
    {
    case voice::Phase::idle:
        return "idle";
    case voice::Phase::connecting:
        return "connecting";
    case voice::Phase::connected:
        return "connected";
    case voice::Phase::failed:
        return "failed";
    }
    return "idle";
}

std::string rooms(const Snapshot &snap, int skip)
{
    constexpr char error[] = R"({"error":"Could not list voice channels."})";
    std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)> doc(yyjson_mut_doc_new(nullptr),
                                                                        yyjson_mut_doc_free);
    if (!doc)
        return error;
    auto *d = doc.get();
    auto *root = yyjson_mut_obj(d);
    auto *list = yyjson_mut_obj_add_arr(d, root, "rooms");
    if (!list)
        return error;
    yyjson_mut_doc_set_root(d, root);
    int index = 0;
    bool more = false;
    for (const auto &guild : snap.guilds)
    {
        if (!snowflake(guild.id)) // The DM pseudo-guild has no ID.
            continue;
        for (const auto &ch : guild.channels)
        {
            if (ch.type != 2 || !snowflake(ch.id) || index++ < skip)
                continue;
            if (yyjson_mut_arr_size(list) == kPageSize)
            {
                more = true;
                break;
            }
            auto *item = yyjson_mut_arr_add_obj(d, list);
            if (!item || !yyjson_mut_obj_add_str(d, item, "guild_id", guild.id.c_str()) ||
                !yyjson_mut_obj_add_str(d, item, "channel_id", ch.id.c_str()) ||
                !yyjson_mut_obj_add_strn(d, item, "guild", guild.name.data(),
                                         std::min(kNameBytes, guild.name.size())) ||
                !yyjson_mut_obj_add_strn(d, item, "channel", ch.name.data(),
                                         std::min(kNameBytes, ch.name.size())))
                return error;
        }
        if (more)
            break;
    }
    if (!(more ? yyjson_mut_obj_add_int(d, root, "next", skip + kPageSize)
               : yyjson_mut_obj_add_null(d, root, "next")))
        return error;
    // Labels can contain line breaks or end on a truncated UTF-8 character. Keep one ASCII frame.
    std::unique_ptr<char, decltype(&std::free)> encoded(
        yyjson_mut_write(d, YYJSON_WRITE_ESCAPE_UNICODE | YYJSON_WRITE_ALLOW_INVALID_UNICODE,
                         nullptr),
        std::free);
    return encoded ? encoded.get() : error;
}
} // namespace

RemoteControl::RemoteControl(std::shared_ptr<std::atomic<bool>> lease) : lease_(std::move(lease))
{
}

bool RemoteControl::bind_account()
{
    Snapshot s;
    if (!lease_ || !lease_->load() || !Client::instance().snapshot_if_newer(kFresh, s) ||
        s.state != State::ready || s.me_id.empty() || s.session_generation == 0)
        return false;
    account_ = std::move(s.me_id);
    generation_ = s.session_generation;
    revision_ = s.revision;
    current_call_ = std::move(s.voice_channel_id);
    return true;
}

std::string RemoteControl::reply(std::string_view request)
{
    if (account_.empty() || !lease_->load())
        return {};
    auto &client = Client::instance();
    const bool list = request.starts_with("rooms ");
    const bool join = request.starts_with("join ");
    Snapshot snap;
    if (client.snapshot_if_newer(list || join ? kFresh : revision_, snap))
    {
        if (snap.state != State::ready || snap.me_id != account_ ||
            snap.session_generation != generation_)
            return {};
        revision_ = snap.revision;
        current_call_ = std::move(snap.voice_channel_id);
    }
    if (request == "status")
    {
        const auto s = voice::Engine::instance().status();
        const int volume =
            std::isfinite(s.master) ? int(std::clamp(s.master, 0.f, 2.f) * 100 + .5f) : 100;
        auto flag = [](bool value) { return value ? "true" : "false"; };
        return std::string("{\"phase\":\"") + phase_name(s.phase) +
               "\",\"in_call\":" + flag(!current_call_.empty()) + ",\"muted\":" + flag(s.muted) +
               ",\"deafened\":" + flag(s.deafened) + ",\"volume\":" + std::to_string(volume) + "}";
    }
    if (list)
    {
        int offset = 0;
        return number(request.substr(6), 1000000, offset) ? rooms(snap, offset) : kInvalid;
    }
    PhoneVoiceIntent intent;
    if (join)
    {
        const auto args = request.substr(5);
        const auto split = args.find(' ');
        if (split == args.npos)
            return kInvalid;
        const auto guild = args.substr(0, split), channel = args.substr(split + 1);
        if (!snowflake(guild) || !snowflake(channel))
            return kInvalid;
        if (!visible_room(snap, guild, channel))
            return R"({"error":"That server voice channel is unavailable."})";
        intent.op = PhoneVoiceOp::join;
        intent.guild = guild;
        intent.channel = channel;
    }
    else if (current_call_.empty())
        return R"({"error":"No active voice call."})";
    else if (request == "mute" || request == "unmute")
        intent.op = request == "mute" ? PhoneVoiceOp::mute : PhoneVoiceOp::unmute;
    else if (request == "deafen" || request == "undeafen")
        intent.op = request == "deafen" ? PhoneVoiceOp::deafen : PhoneVoiceOp::undeafen;
    else if (request == "leave")
        intent.op = PhoneVoiceOp::leave;
    else if (request.starts_with("volume "))
    {
        intent.op = PhoneVoiceOp::volume;
        if (!number(request.substr(7), 200, intent.volume))
            return R"({"error":"Volume must be a whole number from 0 to 200."})";
    }
    else
        return kInvalid;

    // This snapshot selects the target; Client checks the same scope and weak lease at dispatch.
    if (!lease_->load())
        return {};
    intent.lease = lease_;
    intent.account = account_;
    intent.generation = generation_;
    if (!join)
        intent.expected_call = current_call_;
    client.request_phone_voice(std::move(intent));
    return kOk;
}
} // namespace dc::foreground
#endif
