/* PSCord - Game Base action-card manager.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The card itself is a JS button injected into the action-cards bundle by the
 * Hermes hook (see src/gamebase/hermes_ui.c). This module owns the lifecycle:
 * find SceShellUI, install the hook while it is stopped, service the patching
 * handshake while it runs, and reinstall after the shell respawns.
 */
#include "gamebase/gamebase.h"

#include "gamebase/gamebase_install.h"
#include "gamebase/hermes_ui.h"
#include "stream/stream_log.h"

#include <ps5/kernel.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace gamebase
{
namespace
{

constexpr const char *kEnablePath = "/data/ps5discord/gamebase.on";
constexpr const char *kForcePath = "/data/ps5discord/gamebase.force";
constexpr const char *kRestartPath = "/data/ps5discord/gamebase.restart";
// The bundle is evaluated once per SceShellUI. If it was already evaluated
// before the hook existed, only a shell restart makes it pass through again.
constexpr int kRestartAfterS = 8;
constexpr int kRestartDeadlineS = 15 * 60;
constexpr int kRestartAttempts = 2;
constexpr int kPollMs = 50;
constexpr int kProcessCheckMs = 1000;

std::mutex g_mu;
Status g_status;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_fw_allowed_override{false};
std::atomic<bool> g_fw_gate_logged{false};
std::thread g_thread;

bool exists(const char *path)
{
    return ::access(path, F_OK) == 0;
}

pid_t find_shell()
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0))
    {
        return -1;
    }
    std::string buf;
    buf.resize(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0))
    {
        return -1;
    }
    for (size_t at = 0; at < size;)
    {
        const auto *ki = reinterpret_cast<const struct kinfo_proc *>(buf.data() + at);
        at += ki->ki_structsize ? size_t(ki->ki_structsize) : sizeof(*ki);
        if (ki->ki_pid > 0 && std::strcmp(ki->ki_comm, "SceShellUI") == 0)
        {
            return ki->ki_pid;
        }
    }
    return -1;
}

void set_status(const Status &status)
{
    std::lock_guard<std::mutex> hold(g_mu);
    g_status = status;
}

Status get_status()
{
    std::lock_guard<std::mutex> hold(g_mu);
    return g_status;
}

void run(std::function<bool()> busy)
{
    pid_t pid = -1;
    bool installed = false;
    bool shell_patched = false;
    bool reinstall_disabled = false;
    unsigned patches_seen = hermes_ui_patch_count();
    auto installed_at = std::chrono::steady_clock::now();
    auto restart_deadline = std::chrono::steady_clock::now();
    auto next_restart_at = installed_at + std::chrono::seconds(kRestartAfterS);
    auto next_process_check = std::chrono::steady_clock::now();
    auto last_unexpected_change = std::chrono::steady_clock::time_point{};
    int unexpected_changes = 0;
    int restart_attempts = 0;

    while (!g_stop.load())
    {
        if (!enabled())
        {
            if (installed)
            {
                slog("[gamebase] disabled; the hook stays until SceShellUI restarts\n");
                gamebase_reset();
                installed = false;
                pid = -1;
            }
            Status status;
            status.enabled = false;
            status.patches = patches_seen;
            set_status(status);
            // Disabling and re-enabling the feature is the documented way to
            // retry after the crash-loop guard gave up.
            reinstall_disabled = false;
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= next_process_check)
        {
            next_process_check = now + std::chrono::milliseconds(kProcessCheckMs);
            const pid_t found = find_shell();
            if (found > 0 && found != pid)
            {
                if (installed)
                {
                    slog("[gamebase] SceShellUI respawned (pid %d -> %d)\n", int(pid), int(found));
                    // A shell that dies twice inside a minute is most likely
                    // dying because of our hook. Stop reinstalling before it
                    // turns into a crash loop the player cannot escape.
                    if (last_unexpected_change != std::chrono::steady_clock::time_point{} &&
                        now - last_unexpected_change < std::chrono::seconds(60))
                    {
                        ++unexpected_changes;
                    }
                    else
                    {
                        unexpected_changes = 1;
                    }
                    last_unexpected_change = now;
                    if (unexpected_changes >= 2)
                    {
                        reinstall_disabled = true;
                        ::unlink(kRestartPath);
                        slog("[gamebase] CRASH-LOOP GUARD: SceShellUI died %d times in under a "
                             "minute; leaving it alone. GAMEBASE OFF then ON retries\n",
                             unexpected_changes);
                    }
                }
                gamebase_reset();
                pid = found;
                installed = false;
                shell_patched = false;
                patches_seen = hermes_ui_patch_count();
            }
        }
        if (pid <= 0)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(kProcessCheckMs));
            continue;
        }
        if (reinstall_disabled)
        {
            Status status;
            status.enabled = true;
            status.patches = patches_seen;
            set_status(status);
            std::this_thread::sleep_for(std::chrono::seconds(5));
            continue;
        }

        if (!installed)
        {
            slog("[gamebase] installing Hermes hook into SceShellUI pid=%d\n", int(pid));
            if (gamebase_install(pid) != 0)
            {
                slog("[gamebase] install failed; retrying\n");
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            installed = true;
            installed_at = std::chrono::steady_clock::now();
            restart_deadline = installed_at + std::chrono::seconds(kRestartDeadlineS);
            if (next_restart_at < installed_at + std::chrono::seconds(kRestartAfterS))
            {
                next_restart_at = installed_at + std::chrono::seconds(kRestartAfterS);
            }
            slog("[gamebase] hook installed (cave armed)\n");
        }

        gamebase_poll(pid);

        const unsigned patches = hermes_ui_patch_count();
        if (patches != patches_seen)
        {
            patches_seen = patches;
            shell_patched = true;
            slog("[gamebase] action-cards bundle patched (%u)\n", patches);
            ::unlink(kRestartPath); // the one-time shell restart is no longer needed
        }

        // Optional: the bundle may have been evaluated before the hook was in
        // place. Only an explicit flag authorises the one-time restart.
        const bool restart_armed = exists(kRestartPath);
        if (restart_armed && !shell_patched && std::chrono::steady_clock::now() >= next_restart_at)
        {
            const bool is_busy = busy && busy();
            if (is_busy && std::chrono::steady_clock::now() < restart_deadline)
            {
                // Killing the home UI during a call or while the app is open
                // closes it for the player; wait for an idle moment.
            }
            else if (is_busy)
            {
                slog("[gamebase] shell restart skipped while busy; remove %s to stop\n",
                     kRestartPath);
                ::unlink(kRestartPath);
            }
            else if (restart_attempts >= kRestartAttempts)
            {
                slog("[gamebase] shell restart gave up after %d attempts\n", restart_attempts);
                ::unlink(kRestartPath);
            }
            else
            {
                restart_attempts++;
                slog("[gamebase] restarting SceShellUI once (attempt %d of %d) so the action "
                     "cards reload through the hook\n",
                     restart_attempts, kRestartAttempts);
                if (::kill(pid, SIGKILL) != 0)
                {
                    slog("[gamebase] kill(%d) failed; remove %s to stop trying\n", int(pid),
                         kRestartPath);
                    ::unlink(kRestartPath);
                }
                else if (restart_attempts >= kRestartAttempts)
                {
                    // The second kill is the last one regardless of outcome.
                    ::unlink(kRestartPath);
                }
                // The reinstall waits for the new shell to come up. Give the
                // bundle a full minute to pass through the hook before a
                // second kill, so a deliberate restart cannot look like a
                // crash loop to the guard above.
                next_restart_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                gamebase_reset();
                installed = false;
                pid = -1;
                next_process_check = std::chrono::steady_clock::now();
            }
        }

        Status status;
        status.enabled = true;
        status.installed = installed;
        status.pid = installed ? int(pid) : 0;
        status.patches = patches_seen;
        status.restart_armed = restart_armed;
        set_status(status);

        std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
    }

    Status status;
    status.enabled = enabled();
    status.patches = hermes_ui_patch_count();
    set_status(status);
}

} // namespace

void start(std::function<bool()> busy)
{
    if (g_thread.joinable())
    {
        return;
    }
    g_stop.store(false);
    g_thread = std::thread([busy = std::move(busy)] { run(busy); });
}

void stop()
{
    g_stop.store(true);
    if (g_thread.joinable())
    {
        g_thread.join();
    }
}

void set_firmware_allowed(bool allowed)
{
    g_fw_allowed_override.store(allowed);
}

bool firmware_allowed()
{
    if (g_fw_allowed_override.load() || exists(kForcePath))
    {
        return true;
    }
    const uint32_t fw_hi = (kernel_get_fw_version() >> 16) & 0xffffu;
    return fw_hi > 0 && fw_hi < 0x1160u;
}

bool enabled()
{
    if (!exists(kEnablePath))
    {
        return false;
    }
    if (!firmware_allowed())
    {
        if (!g_fw_gate_logged.exchange(true))
        {
            slog("[gamebase] disabled on FW >= 11.60; use Phone Remote (:9192)\n");
        }
        return false;
    }
    return true;
}

bool set_enabled(bool on)
{
    {
        Status status = get_status();
        status.enabled = on;
        set_status(status);
    }
    if (!on)
    {
        ::unlink(kEnablePath);
        ::unlink(kRestartPath);
        return true;
    }
    ::mkdir("/data/ps5discord", 0777);
    FILE *file = std::fopen(kEnablePath, "w");
    if (!file)
    {
        return false;
    }
    std::fputs("enabled\n", file);
    std::fclose(file);
    return true;
}

Status status()
{
    return get_status();
}

} // namespace gamebase
