// PSCord - Synthetic foreground state behind the actual loopback TLS remote.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef PSCORD_FOREGROUND_REMOTE_TEST
#include <sys/stat.h>
#include <unistd.h>

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "dc/client.hpp"
#include "foreground/voice_remote.hpp"
#include "voice/engine.hpp"

namespace
{
std::mutex lock;
dc::Snapshot model;
voice::Status audio;
std::vector<dc::PhoneVoiceIntent> intents;
std::shared_ptr<std::atomic<bool>> held_lease;

const char *op_name(dc::PhoneVoiceOp op)
{
    using enum dc::PhoneVoiceOp;
    switch (op)
    {
    case join:
        return "join";
    case leave:
        return "leave";
    case mute:
        return "mute";
    case unmute:
        return "unmute";
    case deafen:
        return "deafen";
    case undeafen:
        return "undeafen";
    case volume:
        return "volume";
    }
    return "unknown";
}

void show_intents()
{
    std::putchar('[');
    const char *sep = "";
    for (const auto &i : intents)
    {
        auto lease = i.lease.lock();
        // Account and channel IDs are synthetic decimal strings. No QR goes to this pipe.
        std::printf("%s{\"op\":\"%s\",\"account\":\"%s\",\"generation\":%" PRIu64
                    ",\"expected_call\":\"%s\",\"guild\":\"%s\",\"channel\":\"%s\",\"volume\":%d,"
                    "\"live\":%s}",
                    sep, op_name(i.op), i.account.c_str(), i.generation, i.expected_call.c_str(),
                    i.guild.c_str(), i.channel.c_str(), i.volume,
                    lease && lease->load() ? "true" : "false");
        sep = ",";
    }
    std::puts("]");
}

dc::Channel channel(const std::string &id, const std::string &name, int type)
{
    dc::Channel ch;
    ch.id = id;
    ch.name = name;
    ch.type = type;
    ch.topic = "unrelated fixture topic";
    ch.voice_users.emplace_back().name = "unrelated fixture user";
    return ch;
}

void populate()
{
    model.state = dc::State::ready;
    model.me_id = "11";
    model.revision = 1;
    model.session_generation = 41;
    model.voice_guild_id = "21";
    model.voice_channel_id = "31";
    model.qr_url = "unrelated fixture login flow";
    model.messages.emplace_back().content = "unrelated fixture message";
    auto &dm = model.guilds.emplace_back();
    dm.name = "unrelated fixture DM";
    dm.channels.push_back(channel("81", "unrelated private room", 1));
    dm.channels.push_back(channel("82", "unrelated group", 3));
    auto &g = model.guilds.emplace_back();
    g.id = "21";
    g.name = "Test club";
    g.channels.push_back(channel("32", "Text only", 0));
    g.channels.push_back(channel("33", "Stage only", 13));
    g.channels.push_back(channel("31", "Voice \"room\"\n\x1b 🎵", 2));
    for (int n = 40; n < 49; ++n)
        g.channels.push_back(channel(std::to_string(n), "Room " + std::to_string(n), 2));
    auto &other = model.guilds.emplace_back();
    other.id = "22";
    other.name = "A second club";
    other.channels.push_back(channel("61", "A different channel", 2));
    audio.phase = voice::Phase::connected;
    audio.text = "unrelated fixture diagnostic";
}
} // namespace

namespace dc
{
Client &Client::instance()
{
    static Client client;
    return client;
}
bool Client::snapshot_if_newer(uint64_t revision, Snapshot &out)
{
    std::lock_guard hold(lock);
    if (model.revision == revision)
        return false;
    out = model;
    return true;
}
void Client::request_phone_voice(PhoneVoiceIntent intent)
{
    std::lock_guard hold(lock);
    intents.push_back(std::move(intent)); // Leave it queued until the fixture inspects its scope.
}
} // namespace dc

namespace voice
{
struct Engine::Impl
{
};
Engine::Engine() = default;
Engine::~Engine() = default;
Engine &Engine::instance()
{
    static Engine engine;
    return engine;
}
Status Engine::status() const
{
    std::lock_guard hold(lock);
    return audio;
}
} // namespace voice

int main(int argc, char **argv)
{
    // The synthetic QR goes only to a separate, inherited anonymous pipe, never to test logs.
    const int fd = argc == 2 ? std::atoi(argv[1]) : -1;
    struct stat st
    {
    };
    if (fd < 3 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode))
        return 2;
    FILE *qr = fdopen(fd, "w");
    if (!qr)
        return 2;
    populate();
    auto &remote = dc::foreground::VoiceRemote::instance();
    char line[64];
    while (std::fgets(line, sizeof(line), stdin))
    {
        std::string_view cmd(line);
        if (cmd == "start\n")
            remote.start();
        else if (cmd == "stop\n")
            remote.stop();
        else if (cmd == "quit\n")
            break;
        else if (cmd == "state\n")
        {
            const auto s = remote.status();
            constexpr const char *phase[] = {"off", "pairing", "connected", "failed"};
            std::printf("%s %d %s\n", phase[static_cast<int>(s.phase)], !s.pairing_uri.empty(),
                        s.message.c_str());
        }
        else if (cmd == "qr\n")
        {
            std::fprintf(qr, "%s\n", remote.status().pairing_uri.c_str());
            std::fflush(qr);
        }
        else if (cmd == "intents\n")
        {
            std::lock_guard hold(lock);
            show_intents();
        }
        else if (cmd == "hold\n")
        {
            // A dispatcher may already hold a strong reference; revocation must flip the flag.
            std::lock_guard hold(lock);
            if (intents.empty() || !(held_lease = intents.back().lease.lock()))
                return 2;
        }
        else
        {
            std::lock_guard hold(lock);
            if (cmd == "swap\n")
                model.me_id = "12";
            else if (cmd == "unscoped\n")
                model.session_generation = 0;
            else if (cmd == "renew\n")
                ++model.session_generation;
            else if (cmd == "move\n")
            {
                model.voice_guild_id = "22";
                model.voice_channel_id = "61";
            }
            else if (cmd == "logout\n")
                model.state = dc::State::login;
            else if (cmd == "hide\n")
                model.guilds[1].channels.erase(model.guilds[1].channels.begin() + 2);
            else
                return 2;
            ++model.revision;
        }
        if (cmd != "state\n" && cmd != "intents\n")
            std::puts("ok");
        std::fflush(stdout);
    }
    remote.stop();
    std::fclose(qr);
    return 0;
}
#endif
