// ps5-homebrew-ui - Application entry point.
// Copyright (C) 2026 BlackBearReloaded
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Opens the display, controller and audio, then runs the shell every frame:
// read input, update, play the sounds it asked for, draw, present. Lifecycle
// markers and frame pacing are logged for hardware runs.

#include "app/shell.hpp"
#include "app/tour.hpp"
#include "audio/cues.hpp"
#include "audio/mixer.hpp"
#include "audio/music.hpp"
#include "core/boot_guard.hpp"
#include "core/frame_stats.hpp"
#include "core/input.hpp"
#include "core/save_file.hpp"
#include "core/settings.hpp"
#include "core/version.hpp"
#include "demo/catalog.hpp"
#include "gfx/canvas.hpp"
#include "gfx/renderer.hpp"
#include "platform/ps5/audio_out.hpp"
#include "platform/ps5/display_egl.hpp"
#include "platform/ps5/pad.hpp"
#include "platform/ps5/system.hpp"
#include "dc/client.hpp"
#include "dc/net/http.hpp"
#include "dc/net/http_server.hpp"
#include "health/firmware_profile.hpp"
#include "health/health_service.hpp"
#include "health/signing_key.hpp"
#include "i18n/i18n.hpp"
#include "update/updater.hpp"
#include "voice/bg_client.hpp"
#include "voice/engine.hpp"
#include "ui/fonts.hpp"

#include <cstring>
#include <GL/glcorearb.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

extern "C" void hui_heap_stats(std::size_t *live_bytes, std::size_t *peak_bytes,
                               std::size_t *blocks, std::size_t *failures);

extern "C" void dc_report_missing_imports(void);

namespace
{

constexpr const char *kAssets = "/app0/assets";
// {"invite": "discord.gg/..."}: the community server PSCord invites people to.
constexpr const char *kInviteConfig = "https://desstannsoftware.com/pscord/config.json";
// Published on GitHub Releases; every launch installs a newer signed version first.
constexpr const char *kUpdateManifest =
    "https://github.com/DanBudszzz/pscord/releases/latest/download/update.json";
constexpr const char *kProfileManifest =
    "https://github.com/DanBudszzz/pscord/releases/latest/download/fw-profiles-v1.json";
// Settings live in the title's own save area.
constexpr const char *kDataRoot = "/download0/hui";
// Development output (the tour's pictures and report, the log). A title's
// sandbox has no /data, so it lives in the title's own storage. While the
// title runs, a PC can *read* the folder over FTP as
// /mnt/sandbox/<TITLE_ID>_000/download0/hui/dev, but cannot write there.
constexpr const char *kDevRoot = "/download0/hui/dev";
// Requests therefore come in through the install folder, which a PC can
// write: /data/homebrew/<TITLE_ID>/dev/request.txt is /app0/dev/request.txt
// here. One line: "tour <design id|all> <token>" or "quit - <token>". A
// request is honoured once per token (the last one is remembered in kDevRoot).
constexpr const char *kRequestPath = "/app0/dev/request.txt";
// How long a finished tour stays up so the PC can copy its evidence (the
// storage is unmounted when the title closes) before the app closes itself.
constexpr double kCollectSeconds = 240.0;
// Quarter of a quarter: the title's storage is small and a tour takes
// hundreds of pictures. Enough to compare layout and colour with the PC's.
constexpr int kCaptureWidth = 480;
constexpr int kCaptureHeight = 270;

void log_heap(std::uint64_t frames)
{
    std::size_t live = 0;
    std::size_t peak = 0;
    std::size_t blocks = 0;
    std::size_t failures = 0;
    hui_heap_stats(&live, &peak, &blocks, &failures);
    hui::sys::log("[HUI] heap frames=%llu live=%zu peak=%zu blocks=%zu failures=%zu",
                  static_cast<unsigned long long>(frames), live, peak, blocks, failures);
}

// Opens at *resolution (an index into Settings::kResolutions), falling back
// to 1080p; *resolution reports the mode that opened.
bool open_display(hui::ps5::Display &display, int *resolution)
{
    using hui::Settings;
    const Settings::Resolution &mode = Settings::kResolutions[*resolution];
    if (display.open(mode.width, mode.height))
    {
        hui::sys::log("[HUI] display mode %s %dx%d", mode.label, display.width(), display.height());
        return true;
    }
    if (*resolution == 0)
        return false;
    hui::sys::log("[HUI] display mode %s failed, using 1080p", mode.label);
    *resolution = 0;
    return display.open(Settings::kResolutions[0].width, Settings::kResolutions[0].height);
}

bool load_font(hui::gfx::Renderer &renderer, const char *name, hui::gfx::Font *font,
               hui::ui::FontRef *ref)
{
    std::string data;
    const std::string path = std::string(kAssets) + "/fonts/" + name;
    if (!hui::save::read_file(path, &data) || !font->load(data))
    {
        hui::sys::log("[HUI] font %s failed: %s", name, font->error().c_str());
        return false;
    }
    ref->font = font;
    ref->texture = renderer.batch().create_font_texture(*font);
    return true;
}

// The frame as drawn, bottom row first, as a 24-bit BMP (tour pictures).
bool save_picture(const std::string &path, int width, int height)
{
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    const std::uint32_t row = (static_cast<std::uint32_t>(width) * 3 + 3) & ~3u;
    const std::uint32_t size = 54 + row * static_cast<std::uint32_t>(height);
    unsigned char header[54] = {'B', 'M'};
    const auto put = [&](int at, std::uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
            header[at + i] = static_cast<unsigned char>(value >> (8 * i));
    };
    put(2, size);
    put(10, 54);
    put(14, 40);
    put(18, static_cast<std::uint32_t>(width));
    put(22, static_cast<std::uint32_t>(height));
    header[26] = 1;
    header[28] = 24;
    put(34, size - 54);
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr)
        return false;
    bool ok = std::fwrite(header, 1, sizeof(header), file) == sizeof(header);
    std::vector<unsigned char> line(row);
    for (int y = 0; ok && y < height; ++y)
    {
        const unsigned char *in = pixels.data() + static_cast<std::size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x)
        {
            line[static_cast<std::size_t>(x) * 3 + 0] = in[x * 4 + 2];
            line[static_cast<std::size_t>(x) * 3 + 1] = in[x * 4 + 1];
            line[static_cast<std::size_t>(x) * 3 + 2] = in[x * 4 + 0];
        }
        ok = std::fwrite(line.data(), 1, line.size(), file) == line.size();
    }
    return std::fclose(file) == 0 && ok;
}

} // namespace

int main()
{
    using namespace hui;
    sys::log("[HUI] entry");
    sys::log("[HUI] storage dir=%d", save::ensure_directory(kDataRoot) ? 1 : 0);

    const std::string version = read_content_version("/app0/sce_sys/param.json");
    hui::health::BootGuard boot_guard(kDataRoot);
    std::string prev_backup_version;
    const bool has_backup = update::Updater::instance().has_backup(&prev_backup_version);
    const hui::health::BootAction boot_action = boot_guard.begin_boot(version, has_backup);
    sys::log("[HUI] boot version=%s attempts=%d safe=%d backup=%d",
             version.empty() ? "unknown" : version.c_str(), boot_guard.state().boot_attempts,
             boot_action == hui::health::BootAction::enter_safe_mode ? 1 : 0, has_backup ? 1 : 0);
    if (boot_action == hui::health::BootAction::rollback_pending_update)
    {
        std::string rb_err;
        const bool ok = update::Updater::instance().rollback_now(&rb_err);
        const std::string bad_ver = boot_guard.state().pending_update_version.empty()
                                        ? version
                                        : boot_guard.state().pending_update_version;
        boot_guard.record_rollback_done(bad_ver, ok ? "auto_rollback_crash_loop"
                                                    : ("rollback_failed:" + rb_err));
        sys::log("[HUI] auto-rollback ok=%d bad=%s err=%s -> restarting", ok ? 1 : 0,
                 bad_ver.c_str(), rb_err.c_str());
        sys::restart();
    }
    const bool safe_mode = (boot_action == hui::health::BootAction::enter_safe_mode);
    auto &health = hui::health::HealthService::instance();
    health.configure(kDataRoot, kDevRoot, &boot_guard);
    health.set_backup_state(has_backup, prev_backup_version);
    std::atomic<bool> restart_requested{false};
    health.set_callbacks(
        [&restart_requested]() { restart_requested.store(true); },
        [](std::string *err) { return update::Updater::instance().rollback_now(err); },
        [&health]()
        {
            if (health.safe_mode())
                return;
            std::thread(
                [&health]()
                {
                    std::string status;
                    const bool up = voice::bg::ensure_daemon(voice::bg::kElfAppPath, &status);
                    health.set_daemon_up(up);
                    if (up)
                    {
                        const std::string caps = voice::bg::fetch_caps();
                        if (!caps.empty())
                            health.update_daemon_caps_json(caps);
                    }
                })
                .detach();
        });
    hui::health::ProfileBundle cached_profile = hui::health::default_firmware_profile();
    if (hui::health::load_cached_profile(kDataRoot, hui::health::kMaintainerEd25519PubKey,
                                         &cached_profile))
    {
        health.set_profile_seq(cached_profile.seq);
        sys::log("[HUI] loaded cached firmware profile seq=%llu",
                 static_cast<unsigned long long>(cached_profile.seq));
    }
    else
    {
        health.set_profile_seq(cached_profile.seq);
    }
    const std::uint64_t cached_profile_seq = cached_profile.seq;
    const std::string host_ip = dc::net::local_ipv4();
    if (!host_ip.empty())
        health.set_remote_url("http://" + host_ip + ":9192/");

    // The display opens at the saved resolution (1080p if that fails).
    const Settings saved = app::Shell::load_settings(kDataRoot);
    int resolution = ps5::Display::supports_display_modes() ? saved.resolution : 0;
    ps5::Display display;
    if (!open_display(display, &resolution))
    {
        sys::log("[HUI] fatal: display open failed");
        sys::park();
    }

    gfx::Renderer renderer;
    gfx::Font regular;
    gfx::Font semibold;
    gfx::Font display_font;
    gfx::Font mono;
    gfx::Font pixel;
    gfx::Font hand;
    ui::Fonts fonts;
    if (!renderer.init() ||
        !load_font(renderer, "inter-regular.huifont", &regular, &fonts.regular) ||
        !load_font(renderer, "inter-semibold.huifont", &semibold, &fonts.semibold) ||
        !load_font(renderer, "montserrat-medium.huifont", &display_font, &fonts.display) ||
        !load_font(renderer, "dejavu-sans-mono.huifont", &mono, &fonts.mono) ||
        !load_font(renderer, "press-start-2p.huifont", &pixel, &fonts.pixel) ||
        !load_font(renderer, "patrick-hand.huifont", &hand, &fonts.hand))
    {
        sys::log("[HUI] fatal: renderer init failed");
        sys::park();
    }
    demo::Catalog catalog;
    const std::int64_t art_start = sys::monotonic_us();
    if (!catalog.build_covers(renderer, fonts))
        sys::log("[HUI] cover art failed; designs draw without it");
    sys::log("[HUI] cover art %zu covers in %lld ms", catalog.size(),
             static_cast<long long>((sys::monotonic_us() - art_start) / 1000));

    ps5::Pad pad;
    pad.open();
    InputTracker tracker;
    audio::Mixer mixer;
    // A chat app plays no background music: the player stays idle, and its
    // stream slot carries voice calls instead.
    audio::MusicPlayer music;
    static audio::StreamRing call_audio(1u << 15);
    mixer.attach_stream(0, &call_audio);
    mixer.set_stream_gain(0, 1.0f, 0.0f);
    // Call audio is speech, not music: the music volume (default 4/10, -16 dB)
    // made people barely audible.
    mixer.set_stream_follows_music(0, false);
    voice::Engine::instance().set_output(&call_audio);
    if (!safe_mode)
    {
        voice::bg::start_relay(&call_audio);
        // Start the daemon now, not only when a call begins: it is also what
        // reports the running game once the console closes PSCord to start a
        // game. Without elfldr this fails harmlessly and presence stays in-app.
        voice::bg::start_presence_link();
        std::thread(
            [&health, cached_profile_seq]()
            {
                std::string status;
                const bool up = voice::bg::ensure_daemon(voice::bg::kElfAppPath, &status);
                sys::log("[HUI] background daemon %s (%s)", up ? "up" : "unavailable",
                         status.c_str());
                health.set_daemon_up(up);
                if (up)
                {
                    if (cached_profile_seq > 1)
                    {
                        std::string pjson;
                        std::string psig;
                        if (save::read_file(std::string(kDataRoot) + "/fw-profiles.json", &pjson,
                                            512u << 10) &&
                            save::read_file(std::string(kDataRoot) + "/fw-profiles.json.sig", &psig,
                                            1024))
                        {
                            while (!psig.empty() && (psig.back() == '\n' || psig.back() == '\r' ||
                                                     psig.back() == ' '))
                                psig.pop_back();
                            (void)voice::bg::push_signed_profile(pjson, psig);
                        }
                    }
                    const std::string caps = voice::bg::fetch_caps();
                    if (!caps.empty())
                        health.update_daemon_caps_json(caps);
                }
            })
            .detach();
        voice::bg::start_watchdog(voice::bg::kElfAppPath);
    }
    else
    {
        sys::log("[HUI] Safe Mode active: background daemon and updates paused");
    }
    ps5::AudioOut audio_out;
    audio_out.start(mixer);
    audio::SoundBank sounds;
    const auto bank = sounds.load(std::string(kAssets) + "/audio/sfx");
    sys::log("[HUI] sounds files=%d rejected=%d", bank.files, bank.rejected);
    for (const std::string &error : bank.errors)
        sys::log("[HUI] sound rejected %s", error.c_str());

    app::Shell shell(fonts, catalog, kDataRoot, renderer.glass_texture());
    shell.set_version(version);
    dc_report_missing_imports();
    dc::Client::instance().set_invite_source(kInviteConfig, "/data/ps5discord/invite-launches.txt");
    dc::Client::instance().start(std::string(kAssets) + "/cacert.pem",
                                 std::string(kDataRoot) + "/session.txt",
                                 "/data/ps5discord/token.txt");
    dc::Client::instance().start_web(8090);
    dc::Client::instance().set_stream_screen(shell.settings().stream_screen);
    dc::Client::instance().set_stream_quality(shell.settings().stream_preset);
    update::Updater::instance().set_boot_guard(&boot_guard);
    if (!safe_mode)
    {
        const std::string update_work = std::string(kDataRoot) + "/update";
        update::Updater::instance().start(version, kUpdateManifest, update_work);
        std::thread(
            [&health, cached_profile_seq, update_work]()
            {
                save::ensure_directory(update_work);
                const std::string json_dl = update_work + "/fw-profiles-v1.json";
                const std::string sig_dl = update_work + "/fw-profiles-v1.json.sig";
                const dc::net::Response jr = dc::net::download(kProfileManifest, json_dl);
                const dc::net::Response sr =
                    dc::net::download(std::string(kProfileManifest) + ".sig", sig_dl);
                std::string json_bytes;
                std::string sig_bytes;
                if (jr.status >= 200 && jr.status < 300 && sr.status >= 200 && sr.status < 300 &&
                    save::read_file(json_dl, &json_bytes, 512u << 10) &&
                    save::read_file(sig_dl, &sig_bytes, 1024))
                {
                    while (!sig_bytes.empty() &&
                           (sig_bytes.back() == '\n' || sig_bytes.back() == '\r' ||
                            sig_bytes.back() == ' '))
                        sig_bytes.pop_back();
                    hui::health::ProfileBundle loaded;
                    const auto vr = hui::health::load_signed_profile(
                        json_bytes, sig_bytes, hui::health::kMaintainerEd25519PubKey,
                        cached_profile_seq > 0 ? cached_profile_seq : 1, &loaded);
                    if (vr.ok)
                    {
                        (void)hui::health::save_cached_profile(kDataRoot, json_bytes, sig_bytes);
                        health.set_profile_seq(loaded.seq);
                        if (voice::bg::push_signed_profile(json_bytes, sig_bytes))
                        {
                            const std::string caps = voice::bg::fetch_caps();
                            if (!caps.empty())
                                health.update_daemon_caps_json(caps);
                        }
                        sys::log("[HUI] updated signed firmware profile seq=%llu",
                                 static_cast<unsigned long long>(loaded.seq));
                    }
                    else
                    {
                        sys::log("[HUI] rejected remote firmware profile: %s", vr.error.c_str());
                    }
                }
                std::remove(json_dl.c_str());
                std::remove(sig_dl.c_str());
            })
            .detach();
    }
    sys::log("[HUI] version %s designs=%zu", version.empty() ? "unknown" : version.c_str(),
             shell.concept_count());

    // A tour request turns this launch into an unattended validation run:
    // every design is shown with scripted input, pictures and a report are
    // written to kDevRoot, and the app closes itself a while later.
    std::unique_ptr<app::Tour> tour;
    save::ensure_directory(kDevRoot);
    const std::string handled_path = std::string(kDevRoot) + "/handled.txt";
    const std::string report_path = std::string(kDevRoot) + "/tour/report.txt";
    bool quit_requested = false;
    const auto poll_request = [&]()
    {
        std::string request;
        if (!save::read_file(kRequestPath, &request, 256))
            return;
        char verb[16] = {};
        char argument[64] = {};
        char token[64] = {};
        if (std::sscanf(request.c_str(), "%15s %63s %63s", verb, argument, token) != 3)
            return;
        std::string handled;
        save::read_file(handled_path, &handled, 128);
        if (handled == token)
            return; // this request was honoured by an earlier launch (or frame)
        save::write_atomic(handled_path, token);
        if (std::strcmp(verb, "quit") == 0)
        {
            quit_requested = true;
        }
        else if (std::strcmp(verb, "tour") == 0 && !tour)
        {
            save::ensure_directory(std::string(kDevRoot) + "/tour");
            std::remove(report_path.c_str()); // a new report must not be taken for an old one
            const bool all = std::strcmp(argument, "all") == 0;
            tour = std::make_unique<app::Tour>(shell, all ? std::string() : std::string(argument));
            sys::log("[HUI] tour requested: %s token=%s", argument, token);
        }
    };
    poll_request();
    double collect_wait = -1.0; // seconds a finished tour has waited to be collected
    bool healthy_marked = false;
    bool remote_url_refreshed = false;

    std::int64_t previous = sys::monotonic_us();
    std::uint64_t frames = 0;
    FrameStats stats;
    // The FPS readout averages over half a second so the number is readable.
    double fps_seconds = 0.0;
    int fps_frames = 0;
    PadSample samples[64];
    gfx::Canvas capture;
    std::int64_t last_frame_start = sys::monotonic_us();
    for (;;)
    {
        const std::int64_t now = sys::monotonic_us();
        // Animation time is start-to-start (one full frame), not the gap
        // between the previous swap returning and this frame beginning.
        float dt = frames == 0 ? 1.0f / 60.0f : static_cast<float>(now - last_frame_start) / 1e6f;
        last_frame_start = now;
        if (dt > 0.05f)
            dt = 0.05f; // a hitch must not teleport the animations
        const std::size_t count = pad.read(samples);
        InputFrame input = tracker.update(std::span<const PadSample>(samples, count),
                                          static_cast<std::uint64_t>(now));
        if (tour)
            input = tour->step(dt);

        shell.update(input, dt);
        if (shell.take_settings_changed())
        {
            const Settings &settings = shell.settings();
            mixer.set_bus_gain(audio::Bus::music, Settings::gain(settings.music_volume));
            mixer.set_bus_gain(audio::Bus::sfx, Settings::gain(settings.sfx_volume));
            mixer.set_bus_gain(audio::Bus::ui, Settings::gain(settings.ui_volume));
            InputSettings input_settings = tracker.settings();
            input_settings.swap_confirm = settings.swap_confirm;
            tracker.set_settings(input_settings);
            dc::Client::instance().set_stream_screen(settings.stream_screen);
            dc::Client::instance().set_stream_quality(settings.stream_preset);
        }
        const app::Feedback &feedback = shell.feedback();
        for (const audio::CueEvent &event : feedback.cues)
        {
            sounds.play(mixer, event.set == audio::SoundSet::count ? shell.sound_set() : event.set,
                        event);
            if (event.cue == audio::Cue::complete || event.cue == audio::Cue::welcome)
                music.duck();
        }
        if (shell.settings().haptics && feedback.rumble_strength > 0.0f)
            pad.rumble(feedback.rumble_strength, feedback.rumble_seconds);
        pad.tick(dt);
        if (shell.settings().light_bar)
        {
            const gfx::Color accent = shell.accent();
            pad.set_light_bar(static_cast<std::uint8_t>(accent.r * 255.0f),
                              static_cast<std::uint8_t>(accent.g * 255.0f),
                              static_cast<std::uint8_t>(accent.b * 255.0f));
        }
        music.pump(dt);

        shell.compose(renderer);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        renderer.present(0, display.width(), display.height());
        if (tour && !tour->capture().empty())
        {
            // The picture is the same frame drawn once more into a small
            // off-screen target: reading the display surface back is slow, and
            // a quarter-size picture is enough to compare with the PC render.
            if (capture.texture() == 0)
                capture.create(kCaptureWidth, kCaptureHeight, 1);
            capture.bind();
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            renderer.present(capture.framebuffer(), kCaptureWidth, kCaptureHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, capture.framebuffer());
            const std::string path = std::string(kDevRoot) + "/tour/" + tour->capture() + ".bmp";
            const bool ok = save_picture(path, kCaptureWidth, kCaptureHeight);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            sys::log("[HUI] tour picture %s ok=%d", tour->capture().c_str(), ok ? 1 : 0);
            tour->capture_done();
            last_frame_start = sys::monotonic_us(); // saving is slow; the frame was not
        }
        if (!display.swap())
        {
            sys::log("[HUI] fatal: swap failed frame=%llu error=%s",
                     static_cast<unsigned long long>(frames),
                     ps5::egl_error_name(display.last_error()));
            sys::park();
        }
        ++frames;
        const std::int64_t presented = sys::monotonic_us();
        const float frame_ms = static_cast<float>(presented - previous) / 1000.0f;
        app::Telemetry &telemetry = shell.telemetry();
        if (frames == 1)
        {
            sys::log("[HUI] first-swap ok shapes=%zu draws=%zu", renderer.last_instances(),
                     renderer.last_draw_calls());
            const bool hidden = sys::hide_splash_screen();
            sys::log("[HUI] ready splash_hidden=%d", hidden ? 1 : 0);
            log_heap(frames);
        }
        else
        {
            stats.add(static_cast<double>(frame_ms));
            telemetry.push(frame_ms);
            if (tour)
                tour->record_frame(frame_ms, renderer.last_draw_calls(), renderer.last_instances());
        }
        previous = presented;
        telemetry.draw_calls = renderer.last_draw_calls();
        telemetry.instances = renderer.last_instances();
        telemetry.voices = mixer.active_voices();
        fps_seconds += static_cast<double>(frame_ms) / 1000.0;
        ++fps_frames;
        if (fps_seconds >= 0.5)
        {
            telemetry.fps = static_cast<float>(fps_frames / fps_seconds);
            telemetry.average_ms = static_cast<float>(fps_seconds * 1000.0 / fps_frames);
            fps_seconds = 0.0;
            fps_frames = 0;
        }

        if (tour && tour->finished())
        {
            std::string report;
            for (const std::string &line : tour->report())
            {
                sys::log("[HUI] %s", line.c_str());
                report += line + "\n";
            }
            save::write_atomic(report_path, report);
            sys::log("[HUI] tour finished designs=%zu", tour->report().size());
            // The storage is unmounted when the title closes, so the app stays
            // up for a while: the PC copies the evidence, then the app closes.
            tour.reset();
            collect_wait = 0.0;
        }
        if (collect_wait >= 0.0)
            collect_wait += static_cast<double>(frame_ms) / 1000.0;
        if (!remote_url_refreshed && frames >= 900)
        {
            remote_url_refreshed = true;
            const std::string ip = dc::net::local_ipv4();
            if (!ip.empty())
                health.set_remote_url("http://" + ip + ":9192/");
        }
        if (!safe_mode && !healthy_marked && frames >= 900)
        {
            healthy_marked = true;
            boot_guard.mark_healthy(version);
            update::Updater::instance().prune_backups();
            health.set_backup_state(false, {});
            sys::log("[HUI] stability window reached; boot marked healthy");
        }
        if (update::Updater::instance().take_restart() || restart_requested.exchange(false))
        {
            pad.close();
            sys::restart();
        }
        if (frames % 60 == 0)
        {
            poll_request();
            if (quit_requested || collect_wait > kCollectSeconds)
            {
                sys::log("[HUI] closing: %s",
                         quit_requested ? "quit requested" : "tour evidence window over");
                pad.close();
                sys::quit();
            }
        }
        if (stats.count() == 600)
        {
            char summary[160];
            stats.format(summary, sizeof(summary));
            sys::log("[HUI] %s draws=%zu shapes=%zu", summary, renderer.last_draw_calls(),
                     renderer.last_instances());
            sys::log("[HUI] audio grains=%llu errors=%llu voices=%d music=%s underruns=%llu",
                     static_cast<unsigned long long>(audio_out.grains()),
                     static_cast<unsigned long long>(audio_out.errors()), mixer.active_voices(),
                     music.current().c_str(),
                     static_cast<unsigned long long>(mixer.stream_underruns()));
            stats.reset();
            if (frames % 3600 < 600)
                log_heap(frames);
        }
    }
}
