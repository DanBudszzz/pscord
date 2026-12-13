// ps5-discord - App-side client for the background voice daemon.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "voice/bg_client.hpp"

#include "dc/util/base64.hpp"
#include "health/health_service.hpp"
#include "voice/bg_protocol.hpp"
#include "voice/mic.hpp"

#include "audio/stream_ring.hpp"
#include "dc/voice_protocol.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace voice::bg
{
namespace
{

bool send_all(int fd, const char *data, size_t size)
{
    size_t sent = 0;
    while (sent < size)
    {
        // The daemon can be replaced mid-call (Go Live restarts it); a plain
        // send would raise SIGPIPE in the app, whose default action is death.
        const ssize_t n = ::send(fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0)
        {
            return false;
        }
        sent += size_t(n);
    }
    return true;
}

bool send_all(int fd, const std::string &data)
{
    return send_all(fd, data.data(), data.size());
}

// One command, one connection. The daemon closes after the reply line.
bool exchange(const std::string &command, std::string *reply, int timeout_ms)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = inet_addr(kHost);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return false;
    }
    const bool sent = send_all(fd, command + "\n");
    std::string out;
    char buf[2048];
    if (sent)
    {
        for (;;)
        {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
            {
                break;
            }
            out.append(buf, size_t(n));
            if (out.find('\n') != std::string::npos)
            {
                break;
            }
        }
    }
    ::close(fd);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
    {
        out.pop_back();
    }
    if (reply)
    {
        *reply = out;
    }
    return sent && !out.empty();
}

bool send_elf(const std::string &path, std::string *error)
{
    FILE *in = std::fopen(path.c_str(), "rb");
    if (!in)
    {
        *error = "cannot read " + path;
        return false;
    }
    if (std::fseek(in, 0, SEEK_END) != 0)
    {
        std::fclose(in);
        *error = "cannot seek " + path;
        return false;
    }
    const long size = std::ftell(in);
    if (size < 4)
    {
        std::fclose(in);
        *error = "not an ELF: " + path;
        return false;
    }
    if (std::fseek(in, 0, SEEK_SET) != 0)
    {
        std::fclose(in);
        *error = "cannot rewind " + path;
        return false;
    }
    std::vector<char> elf(static_cast<size_t>(size));
    if (std::fread(elf.data(), 1, elf.size(), in) != elf.size())
    {
        std::fclose(in);
        *error = "short read: " + path;
        return false;
    }
    std::fclose(in);
    if (elf[0] != '\x7f')
    {
        *error = "not an ELF: " + path;
        return false;
    }

    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        *error = "socket";
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kElfLoaderPort);
    addr.sin_addr.s_addr = inet_addr(kHost);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        *error = "elfldr (port 9021) is not listening";
        return false;
    }
    const bool ok = send_all(fd, elf.data(), elf.size());
    ::close(fd);
    if (!ok)
    {
        *error = "elfldr closed early";
    }
    return ok;
}

Status cached;
std::mutex cached_mu;
std::atomic<bool> watching{false};

void remember(Status next)
{
    std::lock_guard<std::mutex> hold(cached_mu);
    cached = std::move(next);
}

Status parse_status(const std::string &line)
{
    Status status;
    const auto phase = line.find("phase=");
    if (phase == std::string::npos)
    {
        return status;
    }
    const int value = std::atoi(line.c_str() + phase + 6);
    status.phase = value == 1   ? Phase::connecting
                   : value == 2 ? Phase::connected
                   : value == 3 ? Phase::failed
                                : Phase::idle;
    status.mic = line.find("mic=1") != std::string::npos;
    status.stream_armed = line.find("stream_armed=1") != std::string::npos;
    status.stream =
        line.find(" stream=2") != std::string::npos || line.find(" stream=3") != std::string::npos;
    const auto err = line.find("mic_error=");
    if (err != std::string::npos)
    {
        status.mic_error = line.substr(err + 10);
    }
    if (status.phase == Phase::connecting)
    {
        status.text = "Connecting to the voice channel...";
    }
    else if (status.phase == Phase::failed)
    {
        status.text = status.mic_error.empty() ? "Voice error" : status.mic_error;
    }
    return status;
}

void watch()
{
    if (watching.exchange(true))
    {
        return;
    }
    std::thread(
        []
        {
            for (;;)
            {
                std::string line;
                if (exchange("STATUS", &line, 800))
                {
                    remember(parse_status(line));
                }
                ::usleep(400 * 1000);
            }
        })
        .detach();
}

Status take_live(const Status &local)
{
    std::lock_guard<std::mutex> hold(cached_mu);
    if (cached.phase == Phase::idle)
    {
        return local;
    }
    Status mixed = cached;
    mixed.muted = local.muted;
    return mixed;
}

} // namespace

bool available()
{
    std::string reply;
    return exchange("PING", &reply, 400) && reply == std::string("PONG ") + kVersion;
}

void ensure_party_pump(const std::string &elf_path)
{
    // STATUS reports pump=1 once party-audio-pump has attached. Re-send if the
    // previous injector died after a bg-voice restart.
    std::string status;
    if (exchange("STATUS", &status, 400) && status.find("pump=1") != std::string::npos)
    {
        return;
    }
    static std::mutex send_mu;
    std::lock_guard<std::mutex> hold(send_mu);
    if (exchange("STATUS", &status, 400) && status.find("pump=1") != std::string::npos)
    {
        return;
    }
    std::string error;
    // Prefer /data copy: it is updated over FTP without reinstalling the PKG.
    const char *paths[] = {kPumpElfDataPath, elf_path.c_str(), nullptr};
    for (int i = 0; paths[i]; ++i)
    {
        if (send_elf(paths[i], &error))
        {
            std::printf("[voice] party pump sent (%s)\n", paths[i]);
            return;
        }
    }
    std::printf("[voice] party pump: %s\n", error.c_str());
}

namespace
{

bool start_daemon(const std::string &elf_path, std::string *status, bool with_pump)
{
    const auto ready = [with_pump](std::string *text)
    {
        *text = with_pump ? "background voice started" : "background daemon started";
        if (with_pump)
        {
            watch();
            ensure_party_pump(kPumpElfAppPath);
        }
    };
    if (available())
    {
        ready(status);
        return true;
    }
    std::string error;
    if (!send_elf(elf_path, &error))
    {
        *status = error;
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline)
    {
        ::usleep(100 * 1000);
        if (available())
        {
            ready(status);
            return true;
        }
    }
    *status = "background voice was sent to elfldr but never answered";
    return false;
}

} // namespace

bool ensure_running(const std::string &elf_path, std::string *status)
{
    return start_daemon(elf_path, status, true);
}

bool ensure_daemon(const std::string &elf_path, std::string *status)
{
    return start_daemon(elf_path, status, false);
}

void set_presence_token(const std::string &token)
{
    static std::mutex mu;
    // A sentinel, not empty: the first call must reach the daemon even when it
    // is a logout, because the daemon may still hold a token it saved earlier.
    static std::string pushed = "\x01";
    static std::string inflight = "\x01";
    static unsigned generation = 0;
    unsigned mine = 0;
    {
        std::lock_guard<std::mutex> hold(mu);
        if (token == pushed || token == inflight)
        {
            return;
        }
        inflight = token;
        mine = ++generation;
    }
    std::thread(
        [token, mine]
        {
            const std::string command = token.empty() ? "AUTH -" : "AUTH " + token;
            for (int attempt = 0; attempt < 15; ++attempt)
            {
                {
                    std::lock_guard<std::mutex> hold(mu);
                    if (mine != generation)
                    {
                        return; // a later login or logout superseded this one
                    }
                }
                std::string reply;
                if (exchange(command, &reply, 500) && reply.rfind("OK", 0) == 0)
                {
                    std::lock_guard<std::mutex> hold(mu);
                    if (mine == generation)
                    {
                        inflight.clear();
                        pushed = token;
                    }
                    return;
                }
                ::usleep(800 * 1000);
            }
            // The daemon was not up yet. Leave it unsent so the next attempt,
            // such as the next gateway reconnect, tries again.
            std::lock_guard<std::mutex> hold(mu);
            if (mine == generation)
            {
                inflight.clear();
            }
        })
        .detach();
}

void start_presence_link()
{
    static std::atomic<bool> started{false};
    if (started.exchange(true))
    {
        return;
    }
    std::thread(
        []
        {
            for (;;)
            {
                const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
                if (fd < 0)
                {
                    ::sleep(1);
                    continue;
                }
                timeval tv{};
                tv.tv_sec = 5;
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(kPort);
                addr.sin_addr.s_addr = inet_addr(kHost);
                if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
                    !send_all(fd, "LINK\n"))
                {
                    ::close(fd);
                    ::sleep(1);
                    continue;
                }
                char reply[16] = {};
                ::recv(fd, reply, sizeof(reply), 0);
                // A line every ten seconds. The daemon gives up after thirty
                // without one, which is how a suspended app hands presence
                // over to the daemon.
                while (send_all(fd, "\n"))
                {
                    ::sleep(10);
                }
                ::close(fd);
                ::sleep(1);
            }
        })
        .detach();
}

bool join(const JoinInfo &info, bool muted, std::string *error)
{
    char cmd[2048];
    const std::string guild = dc::bg_encode_guild(info.guild_id);
    const int n = std::snprintf(cmd, sizeof(cmd), "JOIN %s %s %s %s %s %s %c %s",
                                info.endpoint.c_str(), info.token.c_str(), info.session_id.c_str(),
                                info.server_id.c_str(), info.channel_id.c_str(),
                                info.user_id.c_str(), muted ? '1' : '0', guild.c_str());
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(cmd))
    {
        *error = "JOIN command too long";
        return false;
    }
    std::string reply;
    if (!exchange(cmd, &reply, 3000) || reply.rfind("OK", 0) != 0)
    {
        *error = reply.empty() ? "no reply" : reply;
        return false;
    }
    Status pending;
    pending.phase = Phase::connecting;
    pending.text = "Connecting to the voice channel...";
    pending.muted = muted;
    remember(pending);
    watch();
    return true;
}

bool leave(std::string *error)
{
    std::string reply;
    if (!exchange("LEAVE", &reply, 3000) || reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    remember(Status{});
    return true;
}

bool set_muted(bool muted, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("MUTE ") + (muted ? "1" : "0"), &reply, 1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

bool set_deafened(bool deafened, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("DEAF ") + (deafened ? "1" : "0"), &reply, 1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

std::string remote_command()
{
    std::string reply;
    // Short timeout: this runs inside the gateway loop, once every two seconds,
    // and a daemon that is restarting must not stall voice state updates.
    exchange("REMOTE", &reply, 300);
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r'))
    {
        reply.pop_back();
    }
    return reply;
}

bool set_stream_auto(bool on, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("STREAM AUTO ") + (on ? "1" : "0"), &reply, 1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

bool set_stream_source(bool whole_screen, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("STREAM SOURCE ") + (whole_screen ? "screen" : "game"), &reply,
                  1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

bool set_stream_preset(int index, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("STREAM PRESET ") + std::to_string(index), &reply, 1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

bool set_presence_yield(bool on, std::string *error)
{
    std::string reply;
    if (!exchange(std::string("PRESENCE YIELD ") + (on ? "1" : "0"), &reply, 1000) ||
        reply.rfind("OK", 0) != 0)
    {
        if (error)
        {
            *error = reply.empty() ? "no reply" : reply;
        }
        return false;
    }
    return true;
}

std::string status_line()
{
    std::string reply;
    exchange("STATUS", &reply, 1000);
    return reply;
}

std::string fetch_caps()
{
    std::string reply;
    if (!exchange("CAPS", &reply, 600))
    {
        return {};
    }
    if (reply.rfind("OK ", 0) == 0)
    {
        return reply.substr(3);
    }
    return {};
}

bool notify_profile_updated()
{
    std::string reply;
    return exchange("PROFILE", &reply, 1200) && reply.rfind("OK", 0) == 0;
}

bool push_signed_profile(const std::string &json, const std::string &sig_hex)
{
    if (json.empty() || sig_hex.empty())
    {
        return false;
    }
    const std::string b64 = dc::util::base64(json.data(), json.size(), false, true);
    std::string reply;
    return exchange("PROFILE_PUT " + b64 + " " + sig_hex, &reply, 1500) &&
           reply.rfind("OK", 0) == 0;
}

void start_watchdog(const std::string &elf_path)
{
    static std::atomic<bool> started{false};
    if (started.exchange(true))
    {
        return;
    }
    std::thread(
        [elf_path]
        {
            using namespace hui::health;
            int failures = 0;
            int backoff_s = 2;
            for (;;)
            {
                if (HealthService::instance().safe_mode())
                {
                    ::sleep(5);
                    continue;
                }
                if (!HealthService::instance().local_caps().allowed(Feature::daemon_rpc))
                {
                    HealthService::instance().set_daemon_up(false);
                    ::sleep(5);
                    continue;
                }
                if (available())
                {
                    failures = 0;
                    backoff_s = 2;
                    HealthService::instance().set_daemon_up(true);
                    const std::string caps = fetch_caps();
                    if (!caps.empty())
                    {
                        HealthService::instance().update_daemon_caps_json(caps);
                    }
                    ::sleep(10);
                    continue;
                }

                ++failures;
                HealthService::instance().set_daemon_up(false);
                std::string status;
                if (ensure_daemon(elf_path, &status))
                {
                    failures = 0;
                    backoff_s = 2;
                    HealthService::instance().set_daemon_up(true);
                    const std::string caps = fetch_caps();
                    if (!caps.empty())
                    {
                        HealthService::instance().update_daemon_caps_json(caps);
                    }
                }
                else
                {
                    HealthService::instance().local_caps().record_failure(
                        Feature::daemon_rpc, 1,
                        status.empty() ? "Background daemon unreachable" : status, 3);
                    if (failures >= 3)
                    {
                        std::printf("[voice] daemon watchdog tripped after %d failures: %s\n",
                                    failures, status.c_str());
                    }
                    ::sleep(static_cast<unsigned>(backoff_s));
                    backoff_s = std::min(8, backoff_s * 2);
                }
            }
        })
        .detach();
}

Status live(const Status &local)
{
    return take_live(local);
}

void start_relay(hui::audio::StreamRing *ring)
{
    static std::atomic<bool> started{false};
    if (!ring || started.exchange(true))
    {
        return;
    }
    std::thread(
        [ring]
        {
            constexpr size_t kMaxAhead = 48000 / 5; // 200 ms; more means we fell behind
            std::vector<int16_t> pcm(1024 * 2);
            std::vector<float> frames(1024 * 2);
            for (;;)
            {
                const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
                if (fd < 0)
                {
                    ::sleep(1);
                    continue;
                }
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_port = htons(kPort);
                addr.sin_addr.s_addr = inet_addr(kHost);
                char ok[3] = {};
                if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
                    !send_all(fd, std::string("RELAY\n")) ||
                    ::recv(fd, ok, sizeof(ok), MSG_WAITALL) != 3 || std::memcmp(ok, "OK\n", 3) != 0)
                {
                    ::close(fd);
                    ::sleep(1);
                    continue;
                }
                std::printf("[voice] relay attached\n");
                size_t carry = 0; // bytes of a split frame left from the last read
                auto *bytes = reinterpret_cast<char *>(pcm.data());
                // Mixer stopped (home / other game) → ring stays full. Keep draining
                // the socket (discard) so bg-voice does not see EAGAIN. After ~1.5 s
                // still full, close RELAY so the daemon may use the party pump.
                int full_streak = 0;
                for (;;)
                {
                    if (ring->available() >= kMaxAhead)
                    {
                        if (++full_streak > 300)
                        { // 300 * 5 ms ≈ 1.5 s
                            std::printf("[voice] relay: ring stalled, yielding to party pump\n");
                            break;
                        }
                        char discard[4096];
                        while (::recv(fd, discard, sizeof(discard), MSG_DONTWAIT) > 0)
                        {
                        }
                        ::usleep(5 * 1000);
                        continue;
                    }
                    full_streak = 0;
                    const ssize_t n = ::recv(fd, bytes + carry, pcm.size() * 2 - carry, 0);
                    if (n <= 0)
                    {
                        break;
                    }
                    const size_t total = carry + size_t(n);
                    const size_t count = total / 4;
                    for (size_t i = 0; i < count * 2; ++i)
                    {
                        frames[i] = float(pcm[i]) / 32768.0f;
                    }
                    ring->write(frames.data(), count);
                    carry = total - count * 4;
                    std::memmove(bytes, bytes + count * 4, carry);
                }
                std::printf("[voice] relay lost\n");
                ::close(fd);
                ::sleep(1);
            }
        })
        .detach();
}

namespace
{

std::atomic<bool> mic_wanted{false};
std::atomic<bool> mic_thread_started{false};
std::atomic<unsigned> mic_generation{0};
std::atomic<int> mic_active_fd{-1};

// One connection per attach; the daemon keeps it open and reads PCM until the
// socket closes. "MICIN <rate>" is answered with OK when the daemon accepts.
bool mic_connect(int *out_fd, int rate)
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    timeval tv{};
    tv.tv_sec = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = inet_addr(kHost);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return false;
    }
    char command[32];
    const int n = std::snprintf(command, sizeof(command), "MICIN %d\n", rate);
    char reply[4] = {};
    if (n <= 0 || !send_all(fd, command, size_t(n)) || ::recv(fd, reply, 3, MSG_WAITALL) != 3 ||
        std::memcmp(reply, "OK\n", 3) != 0)
    {
        ::close(fd);
        return false;
    }
    *out_fd = fd;
    return true;
}

void mic_relay_loop()
{
    for (;;)
    {
        while (!mic_wanted.load())
        {
            ::usleep(200 * 1000);
        }
        const unsigned gen = mic_generation.load();
        voice::Mic mic;
        std::string error;
        int attempts = 0;
        // The in-app engine releases the microphone a moment after the daemon
        // takes the call; retry briefly instead of giving up on that race.
        while (mic_wanted.load() && mic_generation.load() == gen && !mic.open(error))
        {
            if (attempts++ == 0 || attempts % 20 == 0)
            {
                std::printf("[voice] mic relay: %s\n", error.c_str());
            }
            if (attempts >= 50)
            {
                std::printf("[voice] mic relay: giving up until the next call\n");
                mic_wanted.store(false);
                break;
            }
            ::usleep(100 * 1000);
        }
        if (!mic_wanted.load() || mic_generation.load() != gen)
        {
            continue;
        }
        const int rate = mic.rate();
        bool reported = false;
        std::vector<int16_t> frame;
        while (mic_wanted.load() && mic_generation.load() == gen)
        {
            int fd = -1;
            if (!mic_connect(&fd, rate))
            {
                if (!reported)
                {
                    std::printf("[voice] mic relay: daemon did not accept MICIN\n");
                    reported = true;
                }
                ::usleep(1000 * 1000);
                continue;
            }
            mic_active_fd.store(fd);
            reported = false;
            std::printf("[voice] mic relay attached rate=%d\n", rate);
            while (mic_wanted.load() && mic_generation.load() == gen)
            {
                if (!mic.pop(frame))
                {
                    ::usleep(2 * 1000);
                    continue;
                }
                if (!send_all(fd, reinterpret_cast<const char *>(frame.data()),
                              frame.size() * sizeof(int16_t)))
                {
                    break;
                }
            }
            int expected = fd;
            mic_active_fd.compare_exchange_strong(expected, -1);
            ::close(fd);
            std::printf("[voice] mic relay lost\n");
            if (!mic_wanted.load() || mic_generation.load() != gen)
            {
                break;
            }
            ::usleep(500 * 1000);
        }
        mic.close();
    }
}

} // namespace

void start_mic_relay()
{
    mic_generation.fetch_add(1);
    mic_wanted.store(true);
    const int old = mic_active_fd.exchange(-1);
    if (old >= 0)
    {
        ::shutdown(old, SHUT_RDWR);
    }
    if (mic_thread_started.exchange(true))
    {
        return;
    }
    std::thread(mic_relay_loop).detach();
}

void stop_mic_relay()
{
    mic_wanted.store(false);
    const int old = mic_active_fd.exchange(-1);
    if (old >= 0)
    {
        ::shutdown(old, SHUT_RDWR);
    }
}

} // namespace voice::bg
