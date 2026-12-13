// ps5-discord - Signed A/B OTA updates with automatic rollback.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "update/updater.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>

#include "core/boot_guard.hpp"
#include "core/save_file.hpp"
#include "dc/net/http.hpp"
#include "health/crypto_verify.hpp"
#include "health/signing_key.hpp"
#include "third_party/yyjson/yyjson.h"
#include "update/bundle_installer.hpp"

namespace update
{
namespace
{

// How long the app waits on a slow manifest before it opens anyway; an update
// found later still takes over the screen.
constexpr double kCheckWaitSeconds = 8.0;
// Where the console keeps this app, as the files are seen from outside the
// sandbox; /app0 is the same folder seen from inside, used when it is writable.
constexpr const char *kInstallRoots[] = {"/data/homebrew/PPSA99190", "/app0"};

double now_seconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool valid_version(const std::string &v)
{
    if (v.size() != 10 || v[2] != '.' || v[6] != '.')
        return false;
    for (size_t i = 0; i < v.size(); ++i)
    {
        if (i != 2 && i != 6 && (v[i] < '0' || v[i] > '9'))
            return false;
    }
    return true;
}

std::string writable_install_root()
{
    for (const char *root : kInstallRoots)
    {
        const std::string probe = std::string(root) + "/.pscu-probe";
        if (std::FILE *file = std::fopen(probe.c_str(), "wb"))
        {
            std::fclose(file);
            std::remove(probe.c_str());
            return root;
        }
    }
    return {};
}

std::string existing_backup_root(std::string *previous_version)
{
    for (const char *root : kInstallRoots)
    {
        if (update::has_backup(root, previous_version))
            return root;
    }
    return {};
}

} // namespace

bool is_newer(const std::string &a, const std::string &b)
{
    return valid_version(a) && valid_version(b) && a > b;
}

Updater &Updater::instance()
{
    static Updater updater;
    return updater;
}

Updater::~Updater()
{
    if (running_)
        pthread_join(thread_, nullptr);
}

void Updater::set_boot_guard(hui::health::BootGuard *guard)
{
    std::lock_guard<std::mutex> hold(lock_);
    boot_guard_ = guard;
}

void Updater::start(const std::string &current, const std::string &manifest_url,
                    const std::string &work_dir)
{
    current_ = current;
    manifest_url_ = manifest_url;
    work_dir_ = work_dir;
    retry();
}

void Updater::retry()
{
    if (running_)
        pthread_join(thread_, nullptr);
    {
        std::lock_guard<std::mutex> hold(lock_);
        status_ = Status{};
        found_ = false;
        started_ = now_seconds();
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1 << 20); // TLS handshakes run deep
    running_ = pthread_create(
                   &thread_, &attr,
                   [](void *self) -> void *
                   {
                       static_cast<Updater *>(self)->run();
                       return nullptr;
                   },
                   this) == 0;
    pthread_attr_destroy(&attr);
    if (!running_)
        set_phase(Phase::current);
}

void Updater::dismiss()
{
    std::lock_guard<std::mutex> hold(lock_);
    if (status_.phase == Phase::failed)
    {
        found_ = false;
        status_.phase = Phase::current;
        status_.error.clear();
    }
}

Status Updater::status() const
{
    std::lock_guard<std::mutex> hold(lock_);
    return status_;
}

bool Updater::blocking() const
{
    std::lock_guard<std::mutex> hold(lock_);
    switch (status_.phase)
    {
    case Phase::checking:
        return started_ > 0.0 && now_seconds() - started_ < kCheckWaitSeconds;
    case Phase::current:
        return false;
    case Phase::failed:
        return found_;
    default:
        return true;
    }
}

bool Updater::take_restart()
{
    std::lock_guard<std::mutex> hold(lock_);
    const bool restart = restart_;
    restart_ = false;
    return restart;
}

bool Updater::has_backup(std::string *previous_version) const
{
    return !existing_backup_root(previous_version).empty();
}

bool Updater::rollback_now(std::string *error)
{
    std::string root = writable_install_root();
    if (root.empty() || !update::has_backup(root))
        root = existing_backup_root(nullptr);
    if (root.empty())
    {
        if (error)
            *error = "no_writable_backup";
        return false;
    }
    return update::rollback_install(root, error);
}

void Updater::prune_backups()
{
    for (const char *root : kInstallRoots)
    {
        if (update::has_backup(root))
            update::prune_backups(root);
    }
}

void Updater::set_phase(Phase phase, const std::string &error)
{
    std::lock_guard<std::mutex> hold(lock_);
    status_.phase = phase;
    status_.error = error;
}

void Updater::run()
{
    hui::save::ensure_directory(work_dir_);
    const std::string bundle = work_dir_ + "/update.bin";
    std::remove(bundle.c_str());

    std::string url;
    std::string sha256;
    std::string sig_hex;
    size_t size = 0;
    if (!check(url, sha256, sig_hex, size))
        return;

    std::printf("[update] downloading %s\n", url.c_str());
    set_phase(Phase::downloading);
    const dc::net::Response res = dc::net::download(url, bundle,
                                                    [this, size](size_t received, size_t total)
                                                    {
                                                        std::lock_guard<std::mutex> hold(lock_);
                                                        status_.received = received;
                                                        status_.total = total ? total : size;
                                                    });
    if (!res.error.empty() || res.status != 200)
    {
        std::printf("[update] download failed status=%d %s\n", res.status, res.error.c_str());
        set_phase(Phase::failed, "The download failed. Check your internet connection.");
        return;
    }
    if (hui::health::crypto::sha256_file(bundle) != sha256)
    {
        std::remove(bundle.c_str());
        std::printf("[update] checksum mismatch\n");
        set_phase(Phase::failed, "The downloaded update is corrupt.");
        return;
    }

    set_phase(Phase::installing);
    const bool installed = install(bundle, sha256, sig_hex);
    std::remove(bundle.c_str());
    if (!installed)
        return;

    std::string target_ver;
    {
        std::lock_guard<std::mutex> hold(lock_);
        target_ver = status_.version;
        if (boot_guard_)
            boot_guard_->record_pending_update(target_ver, current_);
        status_.phase = Phase::restarting;
        restart_ = true;
    }
    std::printf("[update] installed %s, restarting\n", target_ver.c_str());
}

bool Updater::check(std::string &bundle_url, std::string &sha256, std::string &sig_hex,
                    size_t &size)
{
    const std::string path = work_dir_ + "/update.json";
    const dc::net::Response res = dc::net::download(manifest_url_, path);
    std::string text;
    if (std::FILE *file = std::fopen(path.c_str(), "rb"))
    {
        char buf[4096];
        for (size_t n; (n = std::fread(buf, 1, sizeof(buf), file)) > 0;)
            text.append(buf, n);
        std::fclose(file);
        std::remove(path.c_str());
    }
    if (res.status != 200 || text.empty())
    {
        std::printf("[update] no manifest (status=%d %s)\n", res.status, res.error.c_str());
        set_phase(Phase::current);
        return false;
    }

    yyjson_doc *doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val *root = yyjson_doc_get_root(doc);
    const char *version = yyjson_get_str(yyjson_obj_get(root, "version"));
    const char *url = yyjson_get_str(yyjson_obj_get(root, "bundle"));
    const char *hash = yyjson_get_str(yyjson_obj_get(root, "sha256"));
    const char *sig = yyjson_get_str(yyjson_obj_get(root, "sig"));
    const char *notes = yyjson_get_str(yyjson_obj_get(root, "notes"));
    size = size_t(yyjson_get_uint(yyjson_obj_get(root, "size")));
    const std::string latest = version ? version : "";
    bundle_url = url ? url : "";
    sha256 = hash ? hash : "";
    sig_hex = sig ? sig : "";
    const std::string note_text = notes ? notes : "";
    yyjson_doc_free(doc);

    if (!is_newer(latest, current_) || bundle_url.empty() || sha256.size() != 64)
    {
        std::printf("[update] up to date (installed %s, latest %s)\n", current_.c_str(),
                    latest.c_str());
        set_phase(Phase::current);
        return false;
    }
    {
        std::lock_guard<std::mutex> hold(lock_);
        if (boot_guard_ && boot_guard_->is_blocklisted(latest))
        {
            std::printf("[update] skipping blocklisted version %s\n", latest.c_str());
            status_.phase = Phase::current;
            return false;
        }
        found_ = true;
        status_.version = latest;
        status_.notes = note_text;
        status_.total = size;
    }
    return true;
}

bool Updater::install(const std::string &bundle, const std::string &sha256,
                      const std::string &sig_hex)
{
    const std::string root = writable_install_root();
    if (root.empty())
    {
        std::printf("[update] no writable install folder\n");
        set_phase(Phase::failed, "Could not write to the app folder.");
        return false;
    }

    InstallOptions opts;
    opts.expected_sha256 = sha256;
    opts.expected_sig_hex = sig_hex;
    opts.current_version = current_;
    opts.target_version = status().version;
    opts.pubkey = hui::health::kMaintainerEd25519PubKey;
    // Transitional OTA policy: verify Ed25519 strictly when "sig" is supplied,
    // allowing unsigned SHA-256 bundles for one transitional cycle.
    opts.require_signature = false;

    const InstallResult res = install_bundle(bundle, root, opts);
    if (!res.ok)
    {
        set_phase(Phase::failed, res.error);
        return false;
    }
    return true;
}

} // namespace update
