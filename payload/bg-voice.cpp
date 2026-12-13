// ps5-discord - Background voice daemon.
// A privileged payload (elfldr :9021). It is not a title, so launching a game
// does not suspend it. The PSCord app hands it the Discord voice session; this
// process owns the microphone, speakers, Opus and DAVE for the rest of the call.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "voice/bg_protocol.hpp"
#include "voice/engine.hpp"
#include "voice/mic_relay.hpp"

#include "audio/mixer.hpp"
#include "audio/stream_ring.hpp"
#include "core/save_file.hpp"
#include "dc/net/tls.hpp"
#include "dc/presence_gateway.hpp"
#include "dc/util/base64.hpp"
#include "dc/voice_protocol.hpp"
#include "gamebase/gamebase.h"
#include "gamebase/gamebase_api.h"
#include "gamebase/kmem_lock.h"
#include "health/capabilities.hpp"
#include "health/firmware_profile.hpp"
#include "health/signing_key.hpp"
#include "platform/ps5/audio_out.hpp"
#include "platform/ps5/notify_toast.hpp"
#include "stream/stream_avcap.h"
#include "stream/stream_session.hpp"
#include "update/bundle_installer.hpp"
#include "voice/autostart.hpp"

#include <ps5/kernel.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern "C"
{
    int sceNetInit(void);
    int sceNetPoolCreate(const char *name, int size, int flags);
    int sceNotificationSend(int userId, bool isLogged, const char *payload);
    // libkernel, but not declared by the payload SDK headers. ftpsrv names itself
    // with it; without a name every ELF payload shows up as "payload.elf".
    int sceKernelSetProcessName(const char *name);
}

namespace
{

namespace autostart = voice::bg::autostart;

constexpr int kPort = 9191;
constexpr const char *kVersion = voice::bg::kVersion;
constexpr const char *kLogPath = "/data/ps5discord/bg-voice.log";

FILE *g_log = nullptr;
bool g_audio = false;
// The PSCord app, while it runs, plays the call on its own main port: a payload
// side port is not on the TV mix. -1 when nobody listens.
std::atomic<int> g_relay{-1};
std::atomic<int> g_pump{-1}; // PartyDaemon MAIN pump — audible on the home menu / over games
std::atomic<bool> g_quit{false};
hui::ps5::AudioOut *g_audio_dev = nullptr;
hui::ps5::AudioOut *g_audio_owner = nullptr;
bool g_fallback_logged = false;
// Keep feeding the pump ~300 ms after speech so MAIN is not open/close per syllable.
int g_pump_hangover = 0;

hui::health::CapabilityRegistry g_caps;
std::mutex g_profile_mu;
std::mutex g_caps_save_mu;
hui::health::ProfileBundle g_profile = hui::health::default_firmware_profile();
bool g_syscall_allowed = false;

void log_line(const char *fmt, ...);

std::string json_escape_str(const std::string &text)
{
    std::string out;
    out.reserve(text.size() + 4);
    for (const char raw : text)
    {
        const unsigned char c = static_cast<unsigned char>(raw);
        if (c == '"' || c == '\\')
        {
            out.push_back('\\');
            out.push_back(raw);
        }
        else if (c < 0x20)
        {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        }
        else
        {
            out.push_back(raw);
        }
    }
    return out;
}

void save_caps_cache()
{
    std::lock_guard<std::mutex> hold(g_caps_save_mu);
    (void)hui::save::write_atomic(voice::bg::kCapsPath, g_caps.to_json());
}

void reload_firmware_health(bool probe_avcap)
{
    using namespace hui::health;
    const uint32_t fw_raw = kernel_get_fw_version();
    const uint16_t fw_hi = static_cast<uint16_t>((fw_raw >> 16) & 0xffffu);

    ProfileBundle bundle = default_firmware_profile();
    ProfileBundle cached;
    if (load_cached_profile(voice::bg::kProfileDir, kMaintainerEd25519PubKey, &cached))
    {
        bundle = std::move(cached);
    }
    const FirmwareRule rule = effective_firmware_rule(bundle, fw_hi);
    {
        std::lock_guard<std::mutex> hold(g_profile_mu);
        g_profile = bundle;
        g_syscall_allowed = rule.enable_syscall_unlock;
    }

    gamebase::set_firmware_allowed(rule.enable_gamebase);

    const auto stream_phase = dc::stream::Session::instance().status().phase;
    const bool stream_active =
        (stream_phase == dc::stream::Phase::live || stream_phase == dc::stream::Phase::connecting);
    const bool do_probe = probe_avcap && !stream_active;
    if (probe_avcap && stream_active)
    {
        log_line("profile reload: stream active, deferring avcap re-probe");
    }

    stream_avcap_probe_info_t probe{};
    std::string avcap_hash = g_caps.avcap_hash();
    if (do_probe)
    {
        stream_avcap_apply_profile(nullptr);
        stream_avcap_get_probe_info(&probe);
        avcap_hash = probe.avcap_hash;

        stream_avcap_profile_t av_prof{};
        av_prof.configured = 1;
        av_prof.allow_video = (rule.avcap_mode != "disabled") ? 1 : 0;
        av_prof.allow_screen = rule.whole_screen_sdr ? 1 : 0;
        av_prof.use_block_1360 = (rule.avcap_mode == "block_1360") ? 1 : 0;
        av_prof.needs_delta =
            (rule.avcap_mode == "delta_1340" || rule.avcap_mode == "block_1360") ? 1 : 0;
        bool module_matched = false;
        for (const auto &mod : rule.avcap2_modules)
        {
            if (!avcap_hash.empty() && avcap_hash.rfind(mod.sha256_prefix, 0) == 0)
            {
                av_prof.query_buffers_off = mod.query_buffers_off;
                av_prof.stream_buffer_off = mod.stream_buffer_off;
                const size_t qn =
                    std::min(mod.query_prologue.size(), sizeof(av_prof.query_prologue));
                if (qn > 0)
                {
                    std::memcpy(av_prof.query_prologue, mod.query_prologue.data(), qn);
                    av_prof.query_prologue_len = qn;
                }
                const size_t sn =
                    std::min(mod.stream_prologue.size(), sizeof(av_prof.stream_prologue));
                if (sn > 0)
                {
                    std::memcpy(av_prof.stream_prologue, mod.stream_prologue.data(), sn);
                    av_prof.stream_prologue_len = sn;
                }
                module_matched = true;
                break;
            }
        }
        if (!rule.avcap2_modules.empty() && !module_matched)
        {
            av_prof.allow_video = 0;
            av_prof.allow_screen = 0;
            log_line("avcap2 module hash %s did not match profile allowlist", avcap_hash.c_str());
        }
        stream_avcap_apply_profile(&av_prof);
        stream_avcap_get_probe_info(&probe);
    }

    const auto prev_sys = g_caps.status(Feature::syscall_filter);
    const auto prev_game = g_caps.status(Feature::avcap_game);
    const auto prev_screen = g_caps.status(Feature::avcap_screen);
    g_caps.reset_for_firmware(fw_raw, avcap_hash, bundle.seq);
    g_caps.record_success(Feature::daemon_rpc, "daemon active");
    if (prev_sys.state == FeatureState::available)
    {
        g_caps.record_success(Feature::syscall_filter, prev_sys.reason);
    }
    else if (!rule.enable_syscall_unlock)
    {
        g_caps.mark_unsupported(Feature::syscall_filter,
                                "Syscall filter unlock gated on unverified firmware");
    }
    else if (prev_sys.state == FeatureState::unsupported)
    {
        g_caps.mark_unsupported(Feature::syscall_filter, prev_sys.reason);
    }

    if (do_probe)
    {
        if (probe.video_supported)
        {
            g_caps.record_success(Feature::avcap_game,
                                  probe.detail[0] ? probe.detail : probe.path_kind);
        }
        else
        {
            g_caps.mark_unsupported(Feature::avcap_game,
                                    probe.detail[0] ? probe.detail : "Capture unsupported");
        }
        if (!probe.video_supported)
        {
            g_caps.mark_unsupported(Feature::avcap_screen, "Capture unavailable");
        }
        else if (!probe.screen_supported)
        {
            g_caps.mark_degraded(Feature::avcap_screen,
                                 "Whole screen unavailable on this firmware — using Game only");
        }
        else
        {
            g_caps.record_success(Feature::avcap_screen, "SDR screen capture available");
        }
    }
    else if (probe_avcap && stream_active)
    {
        if (prev_game.state == FeatureState::available)
        {
            g_caps.record_success(Feature::avcap_game, prev_game.reason);
        }
        if (prev_screen.state == FeatureState::available)
        {
            g_caps.record_success(Feature::avcap_screen, prev_screen.reason);
        }
        else if (prev_screen.state == FeatureState::degraded)
        {
            g_caps.mark_degraded(Feature::avcap_screen, prev_screen.reason);
        }
    }

    if (gamebase::firmware_allowed())
    {
        g_caps.record_success(Feature::gamebase_card, "Allowed by profile");
    }
    else
    {
        g_caps.mark_unsupported(Feature::gamebase_card,
                                "Disabled on FW >= 11.60; use Phone Remote (:9192)");
    }
    save_caps_cache();
}

std::string build_web_health_json()
{
    std::string prev_ver;
    const bool has_bak = update::has_backup("/data/homebrew/PPSA99190", &prev_ver);
    return "{\"ok\":true,\"backup_available\":" + std::string(has_bak ? "true" : "false") +
           ",\"backup_version\":\"" + json_escape_str(prev_ver) +
           "\",\"caps\":" + g_caps.to_json() + "}";
}

bool handle_web_recover(std::string *error)
{
    if (g_link.load(std::memory_order_relaxed) >= 0)
    {
        if (error)
        {
            *error = "close_app_before_rollback";
        }
        return false;
    }
    const std::string root = "/data/homebrew/PPSA99190";
    if (!update::has_backup(root))
    {
        if (error)
        {
            *error = "no_backup_available";
        }
        return false;
    }
    if (!update::rollback_install(root, error))
    {
        return false;
    }
    (void)autostart::sync();
    log_line("remote recovery rolled back %s", root.c_str());
    return true;
}

// A toast is the only feedback while a game owns the screen and PSCord is not
// visible. The schema lives in a pure header so it is host-tested.
constexpr int kSystemUserId = 0xFE;
std::atomic<unsigned> g_toast_seq{0};

void toast(const char *message, const std::string &detail)
{
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    ::gmtime_r(&now, &utc);
    char stamp[32] = {};
    std::strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S.000Z", &utc);
    const unsigned id = unsigned(now) * 4u + (g_toast_seq.fetch_add(1) & 3u);
    const std::string payload = hui::ps5::toast_payload(message, detail, stamp, id);
    if (payload.empty())
    {
        return;
    }
    const int rc = sceNotificationSend(kSystemUserId, true, payload.c_str());
    if (rc < 0)
    {
        log_line("notification failed rc=0x%08x", unsigned(rc));
    }
}

// Go Live changes state on its own thread (the gateway, a start timeout, a
// rejected STREAM_CREATE). Watching the public summary keeps the toasts here
// instead of sprinkling notification calls through the stream code.
void stream_watch()
{
    auto last = dc::presence::stream_summary().phase;
    std::time_t last_failure = 0;
    for (;;)
    {
        if (g_quit.load())
        {
            return;
        }
        ::usleep(1000 * 1000);
        const auto now = dc::presence::stream_summary();
        if (now.phase == last)
        {
            continue;
        }
        if (now.phase == dc::stream::Phase::live && last != dc::stream::Phase::paused)
        {
            toast("PSCord", "You are live on Discord");
            g_caps.record_success(hui::health::Feature::avcap_game, "stream live");
            save_caps_cache();
        }
        else if (now.phase == dc::stream::Phase::connecting && last == dc::stream::Phase::idle)
        {
            // Whatever asked for the stream (phone, card, app, auto-arm), this
            // is the only confirmation that the request arrived.
            toast("PSCord", "Going live on Discord…");
        }
        else if (now.phase == dc::stream::Phase::idle &&
                 (last == dc::stream::Phase::live || last == dc::stream::Phase::paused))
        {
            toast("PSCord", "Go Live ended");
        }
        else if (now.phase == dc::stream::Phase::failed && std::time(nullptr) - last_failure > 10)
        {
            last_failure = std::time(nullptr);
            const std::string reason =
                now.error.empty() ? std::string("Could not start the stream") : now.error;
            g_caps.record_failure(hui::health::Feature::avcap_game, 1, reason, 3);
            save_caps_cache();
            toast("PSCord Go Live failed", reason);
        }
        last = now.phase;
    }
}

// Background presence. The app hands its user token over AUTH so this process
// can report the running game after the console has closed the app; the copy
// on disk lets a restarted daemon pick it up again without the app.
std::mutex g_token_mu;
std::string g_token;
hui::audio::Mixer *g_mixer = nullptr;
std::atomic<bool> g_audio_started{false};
// The app holds this socket open and writes a byte every ten seconds. When it
// goes away (closed for a game, or suspended) the daemon owns presence.
std::atomic<int> g_link{-1};
std::atomic<int> g_mic_fd{-1};

// The voice channel the app joined last. Go Live publishes to it when the app
// is gone, so the target must outlive the JOIN command that named it.
std::mutex g_voice_mu;
voice::JoinInfo g_voice_info;
bool g_voice_known = false;

void link_reader(int fd)
{
    // No heartbeat for 30 s means the app is gone (closed for a game) or
    // suspended. Either way it can no longer send presence, so the daemon may.
    timeval tv{};
    tv.tv_sec = 30;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[64];
    for (;;)
    {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0)
        {
            continue;
        }
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        break;
    }
    int expected = fd;
    if (g_link.compare_exchange_strong(expected, -1))
    {
        log_line("app link lost");
    }
    ::close(fd);
}

// The app's microphone. PSCord is a title, so sceAudioInOpen works there even
// though this payload has no application identity to open it with. The app
// sends mono S16 PCM; the voice engine encodes it exactly as if the capture
// had happened in this process. The socket stays open for the whole call.
void mic_reader(int fd, int rate)
{
    const unsigned generation = voice::MicRelay::instance().attach(rate);
    log_line("mic relay attached rate=%d", rate);
    std::vector<int16_t> samples;
    char buf[4096];
    char odd = 0;
    bool has_odd = false;
    for (;;)
    {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR)
        {
            continue;
        }
        if (n <= 0)
        {
            break;
        }
        size_t i = 0;
        samples.clear();
        // TCP split the stream wherever it liked, so one byte may be left over
        // from the previous read; join it before decoding little-endian S16.
        if (has_odd)
        {
            const uint16_t lo = uint16_t((unsigned char)odd);
            const uint16_t hi = uint16_t((unsigned char)buf[0]);
            samples.push_back(int16_t(uint16_t(lo | (hi << 8))));
            i = 1;
            has_odd = false;
        }
        for (; i + 1 < size_t(n); i += 2)
        {
            const uint16_t lo = uint16_t((unsigned char)buf[i]);
            const uint16_t hi = uint16_t((unsigned char)buf[i + 1]);
            samples.push_back(int16_t(uint16_t(lo | (hi << 8))));
        }
        if (i < size_t(n))
        {
            odd = buf[i];
            has_odd = true;
        }
        if (!samples.empty())
        {
            voice::MicRelay::instance().push(samples.data(), samples.size());
        }
    }
    voice::MicRelay::instance().detach(generation);
    int expected = fd;
    g_mic_fd.compare_exchange_strong(expected, -1);
    ::close(fd);
    log_line("mic relay lost");
}

std::string presence_token()
{
    std::lock_guard<std::mutex> hold(g_token_mu);
    return g_token;
}

void save_presence_token(const std::string &token)
{
    if (token.empty())
    {
        ::unlink(voice::bg::kPresenceTokenPath);
        return;
    }
    FILE *file = std::fopen(voice::bg::kPresenceTokenPath, "wb");
    if (!file)
    {
        log_line("presence token: cannot write %s", voice::bg::kPresenceTokenPath);
        return;
    }
    std::fwrite(token.data(), 1, token.size(), file);
    std::fclose(file);
    ::chmod(voice::bg::kPresenceTokenPath, 0600);
}

std::string load_presence_token()
{
    FILE *file = std::fopen(voice::bg::kPresenceTokenPath, "rb");
    if (!file)
    {
        return {};
    }
    char buf[512] = {};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, file);
    std::fclose(file);
    std::string out(buf, n);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
    {
        out.pop_back();
    }
    return out;
}

void set_presence_token(const std::string &token)
{
    {
        std::lock_guard<std::mutex> hold(g_token_mu);
        g_token = token;
    }
    save_presence_token(token);
    log_line("presence token %s", token.empty() ? "cleared" : "received");
}

// The audio ports are opened on the first call, not at payload start: presence
// works without them, and holding the BGM port on the home screen is not free.
void relay_grain(const int16_t *grain, int frames, void *);

void ensure_audio()
{
    if (g_audio_started.exchange(true) || !g_mixer)
    {
        return;
    }
    static hui::ps5::AudioOut audio;
    g_audio_dev = &audio;
    g_audio_owner = &audio;
    audio.set_tap(relay_grain, nullptr);
    // BGM (1) then voice (2). The voice port is the party-chat bus and is often
    // busy or silent. Never the main port: the foreground game owns that.
    g_audio = audio.start(*g_mixer, 1, true) || audio.start(*g_mixer, 2, true);
    log_line("sceAudioOut %s", g_audio ? "ok (voice/bgm port)" : "FAILED (no side port)");
    // Background playback goes through party-audio-pump.elf (PartyDaemon MAIN),
    // which is the only path confirmed audible on the home menu.
}

static void set_pump_mode(bool on)
{
    if (g_audio_dev)
    {
        g_audio_dev->set_soft_pace(on);
    }
}

// In-app: RELAY socket connected → only the app plays (never the party pump).
// Menu / other game: app closes RELAY after its ring stalls → only the pump.
// soft_pace only while we are actually feeding audible PCM to the pump —
// enabling it on an idle pump connection fills BGM with paced silence and
// crackles the home menu before PSCord is even opened.
// Never switch on EAGAIN; that oscillated and froze PSCord.
void relay_grain(const int16_t *grain, int frames, void *)
{
    auto grain_peak = [&]()
    {
        int peak = 0;
        const int n = frames * 2;
        for (int i = 0; i < n; ++i)
        {
            const int a = grain[i] < 0 ? -grain[i] : grain[i];
            if (a > peak)
                peak = a;
        }
        return peak;
    };

    const int fd = g_relay.load(std::memory_order_relaxed);
    if (fd >= 0)
    {
        if (g_fallback_logged)
        {
            g_fallback_logged = false;
            set_pump_mode(false);
            log_line("relay: app is playing the call");
        }
        const size_t want = size_t(frames) * 4;
        const ssize_t n = ::send(fd, grain, want, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
        {
            int expected = fd;
            if (g_relay.compare_exchange_strong(expected, -1))
            {
                ::close(fd);
            }
            g_fallback_logged = true;
            set_pump_mode(false);
            log_line(g_pump.load(std::memory_order_relaxed) >= 0 ? "relay: app gone, party pump"
                                                                 : "relay: app gone, no pump yet");
        }
        return;
    }
    const int pump = g_pump.load(std::memory_order_relaxed);
    if (pump < 0)
    {
        if (g_fallback_logged)
        {
            set_pump_mode(false);
        }
        return;
    }
    if (!g_fallback_logged)
    {
        g_fallback_logged = true;
        log_line("relay: app gone, party pump");
    }
    const int peak = grain_peak();
    if (peak > 64)
    {
        g_pump_hangover = 60; // ~320 ms @ 256/48k
    }
    else if (g_pump_hangover > 0)
    {
        --g_pump_hangover;
    }
    else
    {
        // Truly idle — no soft_pace, no pump traffic. Menu stays quiet.
        set_pump_mode(false);
        return;
    }
    set_pump_mode(true);
    // Never block the mixer on the pump — ptrace Output is slower than realtime.
    // Dropping here keeps soft_pace on the clock; the pump plays a contiguous
    // thinned stream instead of random catch-up scraps (which sounded like noise).
    const ssize_t n = ::send(pump, grain, size_t(frames) * 4, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
    {
        int expected = pump;
        if (g_pump.compare_exchange_strong(expected, -1))
        {
            ::close(pump);
        }
        set_pump_mode(false);
        g_pump_hangover = 0;
        log_line("pump disconnected errno=%d", errno);
    }
}

void log_line(const char *fmt, ...)
{
    if (!g_log)
    {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_log, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_log);
    std::fflush(g_log);
    ::fsync(fileno(g_log));
}

// Same offsets as the public payload SDK / ps5debug-NG: clear the per-process
// syscall allow-list so sceAudioIn's syscalls are not rejected. Guarded against
// unverified firmware and non-canonical pointers before writing kernel memory.
int unlock_syscall_filter(pid_t pid)
{
    bool allowed = false;
    {
        std::lock_guard<std::mutex> hold(g_profile_mu);
        allowed = g_syscall_allowed;
    }
    if (!allowed)
    {
        return -2;
    }
    const intptr_t kproc = kernel_get_proc(pid);
    intptr_t filter = 0;
    if (!kproc)
    {
        return -1;
    }
    if (kernel_copyout(kproc + 0x3e8, &filter, sizeof(filter)) < 0 ||
        (static_cast<uint64_t>(filter) & 0xffff000000000000ULL) != 0xffff000000000000ULL)
    {
        return -1;
    }
    unsigned long zero = 0;
    unsigned long all = (unsigned long)-1L;
    if (kernel_copyin(&zero, filter + 0xf0, sizeof(zero)) < 0)
    {
        return -1;
    }
    if (kernel_copyin(&all, filter + 0xf8, sizeof(all)) < 0)
    {
        return -1;
    }
    return 0;
}

pid_t find_comm(const char *name)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0))
    {
        return -1;
    }
    std::vector<char> buf(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0))
    {
        return -1;
    }
    for (char *p = buf.data(); p < buf.data() + size;)
    {
        auto *ki = reinterpret_cast<struct kinfo_proc *>(p);
        p += ki->ki_structsize ? ki->ki_structsize : sizeof(*ki);
        if (ki->ki_pid > 0 && !std::strcmp(ki->ki_comm, name))
        {
            return ki->ki_pid;
        }
    }
    return -1;
}

// Payloads have no title network pool. Without one, loopback accepts but the
// Discord voice websocket and UDP discovery never leave the console.
void init_net()
{
    log_line("sceNetInit = %d", sceNetInit());
    log_line("sceNetPool = %d", sceNetPoolCreate("bg-voice", 256 * 1024, 0));
}

pid_t logged_pid(std::int64_t *start_time = nullptr)
{
    FILE *file = std::fopen(kLogPath, "r");
    if (!file)
    {
        return -1;
    }
    char line[256] = {};
    pid_t pid = -1;
    if (start_time != nullptr)
    {
        *start_time = 0;
    }
    while (std::fgets(line, sizeof(line), file))
    {
        if (std::strncmp(line, "bg-voice ", 9) != 0)
        {
            continue;
        }
        if (const char *mark = std::strstr(line, "pid="))
        {
            pid = std::atoi(mark + 4);
        }
        if (start_time != nullptr)
        {
            const char *mark = std::strstr(line, "start=");
            *start_time = mark ? std::strtoll(mark + 6, nullptr, 10) : 0;
        }
    }
    std::fclose(file);
    return pid;
}

// The start time turns a pid in the log into an identity: a pid can be reused
// by an unrelated payload after a crash, and that payload must not be killed.
struct ProcInfo
{
    pid_t pid = -1;
    std::int64_t start = 0; // ki_start.tv_sec
    char comm[32] = {};
};

bool proc_info(pid_t pid, ProcInfo &out)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0))
    {
        return false;
    }
    std::vector<char> buf(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0))
    {
        return false;
    }
    for (char *p = buf.data(); p < buf.data() + size;)
    {
        auto *ki = reinterpret_cast<struct kinfo_proc *>(p);
        p += ki->ki_structsize ? ki->ki_structsize : sizeof(*ki);
        if (ki->ki_pid == pid)
        {
            out.pid = pid;
            out.start = static_cast<std::int64_t>(ki->ki_start.tv_sec);
            std::snprintf(out.comm, sizeof(out.comm), "%s", ki->ki_comm);
            return true;
        }
    }
    return false;
}

// "payload.elf" is the name the loader gives an unnamed ELF. Several unrelated
// payloads share it, so it is only trusted for the pid this daemon logged
// itself, together with that pid's start time.
bool is_ours(const char *comm)
{
    return std::strcmp(comm, "pscord") == 0 || std::strcmp(comm, "bg-voice") == 0 ||
           std::strcmp(comm, "payload.elf") == 0;
}

// True when another process already listens on the daemon port. Probing before
// touching the log's pid means a stale pid cannot get an unrelated process
// killed: only a process that actually holds 9191 is a previous instance.
bool port_busy()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool busy = ::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0;
    ::close(fd);
    return busy;
}

void escalate()
{
    const pid_t me = ::getpid();
    const int self_rc = unlock_syscall_filter(me);
    log_line("unlock self = %d", self_rc);
    if (self_rc == 0)
    {
        g_caps.record_success(hui::health::Feature::syscall_filter, "syscall filter unlocked");
    }
    else if (self_rc == -2)
    {
        g_caps.mark_unsupported(hui::health::Feature::syscall_filter,
                                "Syscall filter unlock gated on unverified firmware");
    }
    else
    {
        g_caps.mark_unsupported(hui::health::Feature::syscall_filter,
                                "Syscall filter pointer check failed");
    }
    // ShellCore's prison can open side audio ports, but it also drops outbound
    // TCP to Discord's voice servers. Keep our own prison so the websocket
    // and UDP discovery can leave the console.
    const pid_t shell = find_comm("SceShellCore");
    if (shell > 0)
    {
        log_line("unlock shellcore %d = %d", shell, unlock_syscall_filter(shell));
    }
    uint8_t caps[16];
    std::memset(caps, 0xff, sizeof(caps));
    log_line("authid = %d", kernel_set_ucred_authid(me, 0x4800000000010003ULL));
    log_line("caps = %d", kernel_set_ucred_caps(me, caps));
}

std::string find_ca()
{
    const char *fixed[] = {"/app0/assets/cacert.pem", "/data/ps5discord/cacert.pem"};
    for (const char *path : fixed)
    {
        if (::access(path, R_OK) == 0)
        {
            return path;
        }
    }
    DIR *dir = ::opendir("/data/homebrew");
    if (!dir)
    {
        return {};
    }
    std::string found;
    while (dirent *ent = ::readdir(dir))
    {
        if (ent->d_name[0] == '.')
        {
            continue;
        }
        std::string path = std::string("/data/homebrew/") + ent->d_name + "/assets/cacert.pem";
        if (::access(path.c_str(), R_OK) == 0)
        {
            found = path;
            break;
        }
    }
    ::closedir(dir);
    return found;
}

std::vector<std::string> split(const std::string &line)
{
    std::vector<std::string> out;
    std::istringstream in(line);
    std::string word;
    while (in >> word)
    {
        out.push_back(word);
    }
    return out;
}

std::string lan_address()
{
    // A connected UDP socket names the interface the console would use for the
    // internet, which is the address a phone on the same Wi-Fi can reach.
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
    {
        return {};
    }
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    ::inet_pton(AF_INET, "9.9.9.9", &to.sin_addr);
    sockaddr_in me{};
    socklen_t len = sizeof(me);
    std::string ip;
    if (::connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr *>(&me), &len) == 0)
    {
        char text[INET_ADDRSTRLEN] = {};
        const auto *b = reinterpret_cast<const unsigned char *>(&me.sin_addr);
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        ip = text;
    }
    ::close(fd);
    return ip == "0.0.0.0" ? std::string() : ip;
}

void web_accept_loop(int server)
{
    for (;;)
    {
        const int fd = ::accept(server, nullptr, nullptr);
        if (fd < 0)
        {
            if (g_quit.load())
            {
                return;
            }
            continue;
        }
        // One thread per request: a phone that keeps the page open must not
        // stall the console's next poll, and the work is a few kilobytes.
        std::thread(
            [fd]
            {
                std::string request;
                char chunk[2048];
                timeval tv{};
                tv.tv_sec = 5;
                ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                while (request.find('\n') == std::string::npos && request.size() < 8000)
                {
                    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
                    if (n <= 0)
                    {
                        break;
                    }
                    request.append(chunk, size_t(n));
                }
                if (!gamebase::handle_web(fd, request))
                {
                    ::close(fd);
                }
            })
            .detach();
    }
}

std::string handle(const std::string &line)
{
    const auto parts = split(line);
    if (parts.empty())
    {
        return "ERR empty";
    }
    if (parts[0] == "PING")
    {
        return std::string("PONG ") + kVersion;
    }
    if (parts[0] == "CAPS")
    {
        return "OK " + g_caps.to_json();
    }
    if (parts[0] == "PROFILE")
    {
        reload_firmware_health(true);
        return "OK seq=" + std::to_string(g_caps.profile_seq());
    }
    if (parts[0] == "PROFILE_PUT" && parts.size() == 3)
    {
        std::vector<unsigned char> decoded;
        if (!dc::util::unbase64(parts[1], decoded) || decoded.empty())
        {
            return "ERR bad_base64";
        }
        const std::string json(reinterpret_cast<const char *>(decoded.data()), decoded.size());
        uint64_t min_seq = 1;
        {
            std::lock_guard<std::mutex> hold(g_profile_mu);
            min_seq = g_profile.seq > 0 ? g_profile.seq : 1;
        }
        hui::health::ProfileBundle next;
        const auto vr = hui::health::load_signed_profile(
            json, parts[2], hui::health::kMaintainerEd25519PubKey, min_seq, &next);
        if (!vr.ok)
        {
            log_line("profile rejected: %s", vr.error.c_str());
            return "ERR " + vr.error;
        }
        if (!hui::health::save_cached_profile(voice::bg::kProfileDir, json, parts[2]))
        {
            return "ERR save_failed";
        }
        reload_firmware_health(true);
        log_line("profile updated seq=%llu", static_cast<unsigned long long>(next.seq));
        return "OK seq=" + std::to_string(next.seq);
    }
    if (parts[0] == "AUTH")
    {
        std::string token = line.size() > 4 ? line.substr(4) : std::string();
        while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
        {
            token.erase(token.begin());
        }
        if (token == "-")
        {
            token.clear();
        }
        set_presence_token(token);
        return "OK";
    }
    if (parts[0] == "STATUS")
    {
        const auto st = voice::Engine::instance().status();
        const auto live = dc::presence::stream_summary();
        std::ostringstream out;
        out << "OK phase=" << int(st.phase) << " audio=" << (g_audio ? 1 : 0)
            << " mic=" << (st.mic ? 1 : 0) << " pump=" << (g_pump.load() >= 0 ? 1 : 0)
            << " mic_relay=" << (voice::MicRelay::instance().active() ? 1 : 0)
            << " presence=" << (presence_token().empty() ? 0 : 1) << " stream=" << int(live.phase)
            << " stream_armed=" << (live.armed ? 1 : 0) << " stream_viewers=" << live.viewers
            << " stream_fps=" << live.fps << " stream_kbps=" << live.kbps
            << " stream_dave=" << (live.dave ? 1 : 0);
        if (!st.mic_error.empty())
        {
            out << " mic_error=" << st.mic_error;
        }
        if (!live.error.empty())
        {
            out << " stream_error=" << live.error;
        }
        return out.str();
    }
    if (parts[0] == "LEAVE")
    {
        dc::presence::request_stream(false);
        dc::presence::set_stream_auto(false);
        voice::Engine::instance().stop();
        log_line("leave");
        return "OK";
    }
    if (parts[0] == "GAMEBASE")
    {
        const std::string sub = parts.size() > 1 ? parts[1] : "STATUS";
        if (sub == "ON")
        {
            if (!gamebase::set_enabled(true))
            {
                return "ERR cannot write /data/ps5discord/gamebase.on";
            }
            log_line("gamebase enabled");
        }
        else if (sub == "OFF")
        {
            gamebase::set_enabled(false);
            log_line("gamebase disabled");
        }
        else if (sub == "RESTART" && parts.size() > 2)
        {
            const char *path = "/data/ps5discord/gamebase.restart";
            if (parts[2] == "ON")
            {
                FILE *file = std::fopen(path, "w");
                if (!file)
                {
                    return "ERR cannot write gamebase.restart";
                }
                std::fputs("allow one SceShellUI restart\n", file);
                std::fclose(file);
            }
            else
            {
                ::unlink(path);
            }
        }
        const auto status = gamebase::status();
        std::ostringstream out;
        out << "OK enabled=" << (status.enabled ? 1 : 0)
            << " installed=" << (status.installed ? 1 : 0) << " pid=" << status.pid
            << " patches=" << status.patches << " restart=" << (status.restart_armed ? 1 : 0);
        return out.str();
    }
    if (parts[0] == "AUTOSTART")
    {
        const std::string sub = parts.size() > 1 ? parts[1] : "STATUS";
        if (sub == "ON")
        {
            FILE *file = std::fopen(autostart::kFlagPath, "w");
            if (!file)
            {
                return "ERR cannot write /data/ps5discord/autostart.on";
            }
            std::fputs("keep the daemon in pldmgr's autoload list\n", file);
            std::fclose(file);
            if (!autostart::sync())
            {
                return "ERR autostart sync failed (see log)";
            }
            log_line("autostart enabled");
        }
        else if (sub == "OFF")
        {
            if (!autostart::unregister())
            {
                return "ERR autostart unregister failed (see log)";
            }
            log_line("autostart disabled");
        }
        const auto status = autostart::status();
        std::ostringstream out;
        out << "OK enabled=" << (status.enabled ? 1 : 0) << " entry=" << (status.entry ? 1 : 0)
            << " autoload=" << (status.autoload ? 1 : 0) << " payload=" << (status.payload ? 1 : 0)
            << " current=" << (status.current ? 1 : 0);
        return out.str();
    }
    if (parts[0] == "QUIT")
    {
        // Stop the capture and UDP socket before exiting; the stream closes
        // itself on Discord when the gateway session ends.
        gamebase::stop();
        dc::presence::request_stream(false);
        dc::stream::Session::instance().stop();
        // Close the audio ports before exiting. Killing this process while a
        // port is open wedges the system audio server.
        g_quit.store(true);
        log_line("quit");
        return "OK";
    }
    if (parts[0] == "PRESENCE" && parts.size() == 3 && parts[1] == "YIELD")
    {
        dc::presence::set_presence_yield(parts[2] == "1");
        log_line("presence yield %s", parts[2].c_str());
        return "OK";
    }
    if (parts[0] == "MUTE" && parts.size() == 2)
    {
        voice::Engine::instance().set_muted(parts[1] == "1");
        return "OK";
    }
    if (parts[0] == "DEAF" && parts.size() == 2)
    {
        voice::Engine::instance().set_deafened(parts[1] == "1");
        return "OK";
    }
    if (parts[0] == "STREAM" && parts.size() >= 2)
    {
        if (parts[1] == "START")
        {
            dc::stream::Options options;
            if (parts.size() >= 3 && parts[2] == "1080")
            {
                options.width = 1920;
                options.height = 1080;
                options.bitrate = 12000000;
            }
            if (parts.size() >= 4 && parts[3] == "60")
            {
                options.fps = 60;
            }
            // START predates the source setting; keep whatever the app chose.
            options.source = dc::presence::stream_summary().whole_screen
                                 ? dc::stream::Source::screen
                                 : dc::stream::Source::game;
            {
                // Go Live needs the channel the app joined.
                std::lock_guard<std::mutex> hold(g_voice_mu);
                if (!g_voice_known)
                {
                    return "ERR no_voice";
                }
                dc::presence::set_stream_target(g_voice_info.guild_id, g_voice_info.channel_id,
                                                g_voice_info.session_id, g_voice_info.user_id);
            }
            dc::presence::set_stream_options(options);
            dc::presence::request_stream(true);
            log_line("stream start %ux%u@%u %s", options.width, options.height, options.fps,
                     options.source == dc::stream::Source::screen ? "screen" : "game");
            return "OK";
        }
        if (parts[1] == "SOURCE" && parts.size() == 3)
        {
            dc::presence::set_stream_source(parts[2] == "screen");
            log_line("stream source %s", parts[2].c_str());
            return "OK";
        }
        if (parts[1] == "PRESET" && parts.size() == 3)
        {
            dc::presence::set_stream_preset(std::atoi(parts[2].c_str()));
            log_line("stream preset %d", dc::presence::stream_preset());
            return "OK";
        }
        if (parts[1] == "STOP")
        {
            dc::presence::request_stream(false);
            log_line("stream stop");
            return "OK";
        }
        if (parts[1] == "AUTO" && parts.size() == 3)
        {
            dc::presence::set_stream_auto(parts[2] == "1");
            log_line("stream auto %s", parts[2].c_str());
            return "OK";
        }
        return "ERR stream";
    }
    if (parts[0] == "JOIN" && (parts.size() == 8 || parts.size() == 9))
    {
        voice::JoinInfo info;
        info.endpoint = parts[1];
        info.token = parts[2];
        info.session_id = parts[3];
        info.server_id = parts[4];
        info.channel_id = parts[5];
        info.user_id = parts[6];
        if (parts.size() == 9)
        {
            info.guild_id = dc::bg_decode_guild(parts[8]);
        }
        else
        {
            info.guild_id = (parts[4] == parts[5]) ? std::string() : parts[4];
        }
        {
            std::lock_guard<std::mutex> hold(g_voice_mu);
            g_voice_info = info;
            g_voice_known = true;
        }
        dc::presence::set_stream_target(info.guild_id, info.channel_id, info.session_id,
                                        info.user_id);
        ensure_audio();
        voice::Engine::instance().start(info);
        voice::Engine::instance().set_muted(parts[7] == "1");
        log_line("join endpoint=%s channel=%s", info.endpoint.c_str(), info.channel_id.c_str());
        return "OK";
    }
    if (parts[0] == "REMOTE")
    {
        // The app polls this while it runs. Only the app's gateway session may
        // move or mute a call it created, so one command at a time crosses the
        // LINK socket rather than the daemon sending its own OP 4.
        dc::presence::VoiceCommand command;
        if (!dc::presence::take_remote_voice(&command))
        {
            return "OK none";
        }
        switch (command.kind)
        {
        case dc::presence::VoiceCommand::Kind::join:
            return "OK join " + dc::bg_encode_guild(command.guild_id) + " " + command.channel_id;
        case dc::presence::VoiceCommand::Kind::leave:
            return "OK leave";
        case dc::presence::VoiceCommand::Kind::flags:
            return std::string("OK flags ") + (command.mute ? "1" : "0") + " " +
                   (command.deaf ? "1" : "0");
        case dc::presence::VoiceCommand::Kind::stream:
            return std::string("OK stream ") + (command.start ? "start" : "stop");
        }
        return "OK none";
    }
    return "ERR unknown";
}

} // namespace

void kill_stragglers(const char *prefix)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0))
    {
        return;
    }
    std::vector<char> buf(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0))
    {
        return;
    }
    const size_t n = std::strlen(prefix);
    for (char *p = buf.data(); p < buf.data() + size;)
    {
        auto *ki = reinterpret_cast<struct kinfo_proc *>(p);
        p += ki->ki_structsize ? ki->ki_structsize : sizeof(*ki);
        if (ki->ki_pid <= 1 || ki->ki_pid == ::getpid())
        {
            continue;
        }
        if (std::strncmp(ki->ki_comm, prefix, n) == 0)
        {
            log_line("stopping %s %d = %d", ki->ki_comm, ki->ki_pid, ::kill(ki->ki_pid, SIGKILL));
        }
    }
}

int main()
{
    ::mkdir("/data/ps5discord", 0777);
    // Name this process before any tool looks it up. pldmgr and the frame-gen
    // payload both otherwise appear as "payload.elf", and anything that kills
    // that name would take the wrong process down.
    const int name_rc = sceKernelSetProcessName("pscord");
    // The SDK's kernel read/write primitives share one unlocked pipe. Take the
    // process-wide lock before the stream, pump and Game Base threads exist.
    kmem_lock_enable();
    ::signal(SIGPIPE, SIG_IGN); // the relay peer can vanish mid-send
    std::int64_t previous_start = 0;
    const pid_t previous = logged_pid(&previous_start);
    const pid_t me = ::getpid();
    ProcInfo self;
    proc_info(me, self);
    g_log = std::fopen(kLogPath, "a");
    if (!g_log)
    {
        return 1;
    }
    // Engine progress is printf'd; keep it in the same file as this log.
    ::dup2(fileno(g_log), STDOUT_FILENO);
    ::dup2(fileno(g_log), STDERR_FILENO);
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    log_line("---");
    log_line("bg-voice %s pid=%d start=%lld name=%d", kVersion, me,
             static_cast<long long>(self.start), name_rc);
    reload_firmware_health(false);
    escalate();
    reload_firmware_health(true);
    gamebase::set_health_provider(build_web_health_json);
    gamebase::set_recover_handler(handle_web_recover);
    // Opt-in boot autostart: keeps the pldmgr copy current and registered.
    // Does nothing unless /data/ps5discord/autostart.on exists.
    autostart::sync();
    // Old party pumps hold ptrace on PartyDaemon and make the next attach fail.
    kill_stragglers("party-audio");
    if (port_busy() && previous > 1 && previous != me)
    {
        // Only a process holding our port is a previous instance. Checking the
        // port first, and the start time second, keeps a stale pid from
        // killing an unrelated payload.elf that reused the number.
        ProcInfo old;
        if (proc_info(previous, old) && is_ours(old.comm) &&
            (previous_start == 0 || old.start == previous_start))
        {
            log_line("stopping previous %d (%s) = %d", old.pid, old.comm, ::kill(old.pid, SIGKILL));
            ::usleep(300 * 1000);
        }
        else
        {
            log_line("port %d is busy; leaving process %d alone", kPort, previous);
        }
    }
    init_net();

    const std::string ca = find_ca();
    if (ca.empty())
    {
        log_line("no cacert.pem; TLS verify will fail");
    }
    else
    {
        dc::net::set_ca_file(ca);
        log_line("ca %s", ca.c_str());
    }

    static hui::audio::StreamRing ring(1u << 15);
    static hui::audio::Mixer mixer;
    mixer.attach_stream(0, &ring);
    mixer.prime_stream(0, 1.0f);
    voice::Engine::instance().set_output(&ring);
    g_mixer = &mixer;

    // Presence is the one daemon job that runs without a call: restore the
    // token the app handed over last time and keep the session ready.
    {
        const std::string saved = load_presence_token();
        if (!saved.empty())
        {
            std::lock_guard<std::mutex> hold(g_token_mu);
            g_token = saved;
            log_line("presence token restored");
        }
    }
    dc::presence::start_background_gateway(presence_token, []
                                           { return g_link.load(std::memory_order_relaxed) >= 0; });

    // When the app closes, its gateway session (and the voice state attached
    // to it) goes away. Go Live claims the channel on the daemon's own gateway,
    // and Discord answers with a fresh voice endpoint and token; restart the
    // voice engine on it so background audio survives the handover.
    dc::presence::set_voice_rejoin(
        [](const dc::presence::VoiceRejoin &change)
        {
            voice::JoinInfo info;
            {
                std::lock_guard<std::mutex> hold(g_voice_mu);
                g_voice_info.endpoint = change.endpoint;
                g_voice_info.token = change.token;
                g_voice_info.session_id = change.session_id;
                g_voice_info.server_id = change.server_id;
                g_voice_info.guild_id = change.guild_id;
                g_voice_info.channel_id = change.channel_id;
                g_voice_info.user_id = change.user_id;
                g_voice_known = true;
                info = g_voice_info;
            }
            dc::presence::set_stream_target(info.guild_id, info.channel_id, info.session_id,
                                            info.user_id);
            const bool muted = voice::Engine::instance().status().muted;
            voice::Engine::instance().start(info);
            voice::Engine::instance().set_muted(muted);
            log_line("voice rejoin endpoint=%s channel=%s", info.endpoint.c_str(),
                     info.channel_id.c_str());
        });

    // The Game Base card is opt-in: it patches the system shell, so the thread
    // stays idle until /data/ps5discord/gamebase.on exists. A one-time shell
    // restart happens only while the app and a call are both idle, and only
    // when gamebase.restart also exists.
    gamebase::start(
        []
        {
            if (g_link.load(std::memory_order_relaxed) >= 0)
            {
                return true;
            }
            const auto stream = dc::presence::stream_summary();
            return stream.in_call || stream.active;
        });

    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(server, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0)
    {
        // Never kill by name here: several payloads are also called payload.elf.
        // The replacement above already stopped the instance that logged this
        // pid; anything else holding 9191 is not ours to take down.
        log_line("port %d already taken; another daemon is running", kPort);
        return 0;
    }
    ::listen(server, 4);
    log_line("listening on 127.0.0.1:%d", kPort);

    // The phone remote. A separate listener, so the LAN never reaches LINK,
    // RELAY, PUMP or the stream commands on 9191; it serves the page and the
    // same /api/* JSON the card uses.
    const int web = ::socket(AF_INET, SOCK_STREAM, 0);
    if (web >= 0)
    {
        int one = 1;
        ::setsockopt(web, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in web_addr{};
        web_addr.sin_family = AF_INET;
        web_addr.sin_port = htons(gamebase::kWebPort);
        web_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (::bind(web, reinterpret_cast<sockaddr *>(&web_addr), sizeof(web_addr)) == 0 &&
            ::listen(web, 4) == 0)
        {
            const std::string ip = lan_address();
            log_line("remote on http://%s:%d", ip.empty() ? "<ps5-ip>" : ip.c_str(),
                     int(gamebase::kWebPort));
            std::thread(web_accept_loop, web).detach();
        }
        else
        {
            log_line("remote port %d unavailable", int(gamebase::kWebPort));
            ::close(web);
        }
    }
    std::thread(stream_watch).detach();

    for (;;)
    {
        const int fd = ::accept(server, nullptr, nullptr);
        if (fd < 0)
        {
            continue;
        }
        std::string line;
        char buf[2048];
        // A client that connects and then says nothing must not stall the
        // daemon: LINK and RELAY replace this with their own timeouts.
        timeval rcv_timeout{};
        rcv_timeout.tv_sec = 5;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_timeout, sizeof(rcv_timeout));
        while (line.find('\n') == std::string::npos && line.size() < 65536)
        {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
            {
                break;
            }
            line.append(buf, size_t(n));
        }
        const std::string raw = line;
        const auto nl = line.find('\n');
        if (nl != std::string::npos)
        {
            line.resize(nl);
        }
        while (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        // The Game Base card is a browser-style client: the same loopback
        // listener answers GET/POST /api/* and the line protocol answers the app.
        if (line.rfind("GET ", 0) == 0 || line.rfind("POST ", 0) == 0)
        {
            gamebase::handle_http(fd, raw);
            continue;
        }
        if (line == "LINK")
        {
            // Presence ownership. The socket stays open; link_reader watches
            // the app's heartbeat and clears g_link when it stops.
            const int snd = 4096;
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
            ::send(fd, "OK\n", 3, 0);
            const int old = g_link.exchange(fd);
            if (old >= 0)
            {
                ::shutdown(old, SHUT_RDWR); // the old reader closes it
            }
            log_line("app link attached");
            std::thread(link_reader, fd).detach();
            continue;
        }
        if (line == "RELAY")
        {
            // This socket stays open: every grain the daemon plays is copied
            // to it so the foreground app can put the call on the TV.
            // ~250 ms of PCM. App backpressure fills this on the home menu; too
            // small and normal relay jitter flips us onto the party pump (stutter).
            const int snd = 48 * 1024;
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
            ::send(fd, "OK\n", 3, 0);
            const int old = g_relay.exchange(fd);
            if (old >= 0)
            {
                ::close(old);
            }
            // Drop the party pump so it detaches PartyDaemon before/while PSCord
            // finishes launching — holding ptrace across title start can panic.
            const int pump = g_pump.exchange(-1);
            if (pump >= 0)
            {
                ::close(pump);
                set_pump_mode(false);
                log_line("relay attached — pump dropped for safe launch");
            }
            else
            {
                log_line("relay attached");
            }
            continue;
        }
        if (line.rfind("MICIN", 0) == 0)
        {
            // "MICIN <rate>". The app captures and streams PCM; this socket
            // stays open. 16 kHz is the voice-chat port the app opens first.
            int rate = 48000;
            if (line.size() > 6)
            {
                const int asked = std::atoi(line.c_str() + 6);
                if (asked == 16000 || asked == 48000)
                {
                    rate = asked;
                }
            }
            ::send(fd, "OK\n", 3, 0);
            const int old = g_mic_fd.exchange(fd);
            if (old >= 0)
            {
                ::shutdown(old, SHUT_RDWR);
            }
            std::thread(mic_reader, fd, rate).detach();
            continue;
        }
        if (line.rfind("PUMP", 0) == 0)
        {
            // "PUMP" or "PUMP ScePartyDaemon". VoiceAndAgent etc. accept Output but
            // are silent on the TV — never soft_pace for those or the call vanishes.
            std::string target = "unknown";
            if (line.size() > 5)
            {
                target = line.substr(5);
                while (!target.empty() && (target.back() == '\r' || target.back() == ' '))
                {
                    target.pop_back();
                }
            }
            /* ShellUI is audible but ptracing it wedges home↔game transitions. */
            const bool audible = target == "ScePartyDaemon" || line == "PUMP";
            if (!audible)
            {
                ::send(fd, "NO\n", 3, 0);
                ::close(fd);
                log_line("party pump rejected target=%s", target.c_str());
                continue;
            }
            // Small buffer + send timeout: ptrace Output is slower than realtime.
            const int snd = 16 * 1024;
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
            timeval tv{};
            tv.tv_usec = 80 * 1000; // 80 ms
            ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
            ::send(fd, "OK\n", 3, 0);
            const int old = g_pump.exchange(fd);
            if (old >= 0)
            {
                ::close(old);
            }
            // Do NOT soft_pace on connect — that paced silence crackles the menu
            // before any Discord audio exists. relay_grain enables it on speech.
            if (g_relay.load(std::memory_order_relaxed) < 0)
            {
                set_pump_mode(false);
            }
            log_line("party pump attached target=%s", target.c_str());
            continue;
        }
        const std::string reply = handle(line) + "\n";
        ::send(fd, reply.data(), reply.size(), 0);
        ::close(fd);
        if (g_quit.load())
        {
            break;
        }
    }
    voice::Engine::instance().stop();
    if (g_audio_owner)
    {
        g_audio_owner->stop();
    }
    log_line("ports closed");
}
