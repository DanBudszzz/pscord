// PSCord - A revocable, single-connection TLS-PSK remote for foreground voice.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#ifdef PSCORD_FOREGROUND_ONLY
#include "foreground/voice_remote.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string_view>

#include "foreground/remote_control.hpp"

#ifdef OPENSSL_NO_PSK
#error Foreground phone controls require OpenSSL built with PSK support
#endif

#ifdef __PROSPERO__
// Not every title sandbox exports listener functions. Unavailable means no remote.
#pragma weak bind
#pragma weak listen
#pragma weak accept
#pragma weak getsockname
#endif

namespace dc::foreground
{
namespace
{
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using namespace std::chrono_literals;

#ifdef PSCORD_FOREGROUND_REMOTE_TEST
#ifdef __PROSPERO__
#error The loopback fixture is host-only
#endif
constexpr auto kPairWindow = 2400ms;
constexpr auto kIdle = 1500ms;
constexpr auto kHandshake = 600ms;
#else
constexpr auto kPairWindow = 90s;
constexpr auto kIdle = 5min;
constexpr auto kHandshake = 4s;
#endif
constexpr auto kFrameTimeout = 3s;
constexpr size_t kMaxFrame = 64;
constexpr size_t kMaxReply = 16 * 1024;
constexpr unsigned kMaxAttempts = 5;
constexpr size_t kRequestsPerSecond = 8;
constexpr char kCipher[] = "ECDHE-PSK-CHACHA20-POLY1305";
constexpr char kIdentity[] = "pscord-voice-v1"; // A protocol label, never the QR secret.
constexpr char kOff[] = "Control voice from a phone on the same Wi-Fi.";

struct Socket
{
    explicit Socket(int fd) : fd(fd)
    {
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    ~Socket()
    {
        close();
    }
    void close()
    {
        if (fd >= 0)
            ::close(fd);
        fd = -1;
    }
    int fd;
};

bool nonblocking(int fd)
{
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
           fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

bool lan_address(in_addr address)
{
#ifdef PSCORD_FOREGROUND_REMOTE_TEST
    return ntohl(address.s_addr) == INADDR_LOOPBACK;
#else
    const auto ip = ntohl(address.s_addr);
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
#endif
}

bool local_address(sockaddr_in &addr)
{
    addr.sin_family = AF_INET;
#ifdef PSCORD_FOREGROUND_REMOTE_TEST
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#else
    // UDP connect selects the local route without transmitting a datagram. TEST-NET-1
    // is numeric: no name lookup, interface scan or external service is involved.
    Socket route(socket(AF_INET, SOCK_DGRAM, 0));
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(9);
    dest.sin_addr.s_addr = htonl(0xc0000201);
    socklen_t size = sizeof(addr);
    if (route.fd < 0 || connect(route.fd, reinterpret_cast<sockaddr *>(&dest), sizeof(dest)) != 0 ||
        getsockname(route.fd, reinterpret_cast<sockaddr *>(&addr), &size) != 0 ||
        size != sizeof(addr))
        return false;
#endif
    addr.sin_port = 0; // Let the OS allocate a port on this address only.
    return addr.sin_family == AF_INET && lan_address(addr.sin_addr);
}

struct PairKey
{
    std::array<unsigned char, 32> bytes{};
    void erase()
    {
        OPENSSL_cleanse(bytes.data(), bytes.size());
    }
    ~PairKey()
    {
        erase();
    }
};

unsigned int provide_psk(SSL *ssl, const char *identity, unsigned char *out, unsigned int capacity)
{
    auto *key = static_cast<PairKey *>(SSL_get_app_data(ssl));
    if (!key || !identity || std::strcmp(identity, kIdentity) != 0 || capacity < key->bytes.size())
        return 0;
    std::memcpy(out, key->bytes.data(), key->bytes.size());
    return static_cast<unsigned int>(key->bytes.size());
}

std::string pairing_uri(const sockaddr_in &addr, const PairKey &key)
{
    char ip[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)))
        return {};
    std::string uri =
        std::string("pscord-voice://") + ip + ":" + std::to_string(ntohs(addr.sin_port)) + "/v1#";
    uri.reserve(uri.size() + 2 * key.bytes.size());
    constexpr char hex[] = "0123456789abcdef";
    for (const auto byte : key.bytes)
    {
        uri += hex[byte >> 4];
        uri += hex[byte & 15];
    }
    return uri;
}

using TlsContext = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
TlsContext context()
{
    TlsContext ctx(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    // TLS 1.3 cipher suites don't express the authentication mode. This single TLS 1.2
    // suite requires the QR key on *both* peers and provides ephemeral keys and an AEAD.
    if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(ctx.get(), TLS1_2_VERSION) != 1 ||
        SSL_CTX_set_cipher_list(ctx.get(), kCipher) != 1)
    {
        ctx.reset();
        return ctx;
    }
    SSL_CTX_set_options(ctx.get(),
                        SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_OFF);
    SSL_CTX_set_psk_server_callback(ctx.get(), provide_psk);
    return ctx;
}
} // namespace

struct VoiceRemote::Impl
{
    std::mutex lifecycle;
    std::mutex state_lock;
    RemoteStatus state{RemotePhase::off, {}, kOff};
    pthread_t thread{};
    bool joinable = false; // start/stop own this under lifecycle; only the worker owns sockets.
    // Replaced only after joining the previous worker. Nothing ever rearms a spent lease.
    std::shared_ptr<std::atomic<bool>> lease;

    bool active() const
    {
        return lease && lease->load();
    }

    void publish(RemotePhase phase, const char *message, std::string uri = {})
    {
        std::lock_guard hold(state_lock);
        if (active())
        {
            if (phase == RemotePhase::off || phase == RemotePhase::failed)
                lease->store(false);
            OPENSSL_cleanse(state.pairing_uri.data(), state.pairing_uri.size());
            state = {phase, std::move(uri), message};
        }
        else
            OPENSSL_cleanse(uri.data(), uri.size());
    }

    bool wait_for(int fd, short events, Deadline until) const
    {
        // A short poll slice keeps stop() bounded without closing a descriptor from
        // another thread (which could race fd reuse), or needing a process-wide signal.
        while (active() && Clock::now() < until)
        {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
            pollfd p{fd, events, 0};
            const int result = poll(&p, 1, int(std::clamp(left, 0ms, 40ms).count()));
            if (result > 0)
                return active() && Clock::now() < until && (p.revents & events) != 0;
            if (result < 0 && errno != EINTR)
                return false;
        }
        return false;
    }

    template <class Operation> int tls_io(SSL *ssl, Deadline until, Operation op) const
    {
        while (active() && Clock::now() < until)
        {
            ERR_clear_error(); // SSL_get_error must see only this operation's errors.
            const int n = op();
            if (n > 0)
                return active() && Clock::now() < until ? n : 0;
            const int error = SSL_get_error(ssl, n);
            if ((error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) ||
                !wait_for(SSL_get_fd(ssl), error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, until))
                break;
        }
        return 0;
    }

    const char *commands(SSL *ssl, RemoteControl &control) const
    {
        auto idle = Clock::now() + kIdle;
        std::array<Deadline, kRequestsPerSecond> recent{};
        size_t slot = 0;
        while (active())
        {
            // Strict half duplex: one ASCII request, one JSON line. A partial frame never
            // extends the idle deadline; no unbounded buffers or pipelined side effects.
            std::array<char, kMaxFrame> frame{};
            size_t used = 0;
            auto until = idle;
            for (;;)
            {
                const int n = tls_io(
                    ssl, until,
                    [&] { return SSL_read(ssl, frame.data() + used, int(frame.size() - used)); });
                if (n == 0)
                    return Clock::now() >= idle ? "Phone controls expired after inactivity."
                                                : "Phone disconnected.";
                if (used == 0)
                    until = std::min(idle, Clock::now() + kFrameTimeout);
                used += size_t(n);
                const auto line = std::string_view(frame.data(), used);
                if (line.find('\n') != line.npos || used == frame.size())
                    break;
            }
            const std::string_view request(frame.data(), used - 1);
            if (frame[used - 1] != '\n' || request.empty() ||
                !std::all_of(request.begin(), request.end(),
                             [](char c) { return c >= ' ' && c <= '~'; }))
                return "Phone sent an invalid voice request.";
            const auto now = Clock::now();
            if (recent[slot] != Deadline{} && now - recent[slot] < 1s)
                return "Phone controls closed: too many requests.";
            recent[slot] = now;
            slot = (slot + 1) % recent.size();
            if (!active() || now >= idle)
                break;
            std::string reply = control.reply(request);
            if (reply.empty())
                return "Voice account or session changed. Pair again to use phone controls.";
            if (reply.size() >= kMaxReply)
                return "Voice response exceeded the phone limit.";
            if (!reply.starts_with("{\"error\":"))
                idle = Clock::now() + kIdle;
            reply += '\n';
            const auto write_by = std::min(idle, Clock::now() + kFrameTimeout);
            size_t sent = 0;
            while (sent < reply.size())
            {
                const int n = tls_io(
                    ssl, write_by,
                    [&] { return SSL_write(ssl, reply.data() + sent, int(reply.size() - sent)); });
                if (n == 0)
                    return "Phone disconnected.";
                sent += size_t(n);
            }
        }
        return "Phone controls are off.";
    }

    void serve()
    {
        auto fail = [&](const char *message) { publish(RemotePhase::failed, message); };
#ifdef __PROSPERO__
        if (!bind || !listen || !accept || !getsockname)
            return fail("This app cannot open a local listener on this system.");
#endif
#ifndef SO_NOSIGPIPE
        // On systems without the per-socket option, mask SIGPIPE only on this worker.
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &blocked, nullptr) != 0)
            return fail("Could not initialize the local socket worker.");
#endif
        RemoteControl control(lease);
        if (!control.bind_account())
            return fail("Sign in to PSCord before pairing a phone.");
        sockaddr_in addr{};
        if (!local_address(addr))
            return fail("No private IPv4 LAN address is available.");
        PairKey key;
        // The title's legacy arc4random shim has a clock fallback. Demand fresh OS entropy
        // through OpenSSL even if the shared process RNG already reports itself seeded.
        if (RAND_load_file("/dev/urandom", 32) != 32 ||
            RAND_priv_bytes(key.bytes.data(), int(key.bytes.size())) != 1)
            return fail("Secure randomness is unavailable; pairing was not started.");
        auto ctx = context();
        if (!ctx)
            return fail("Secure TLS-PSK pairing is unavailable.");
        Socket listener(socket(AF_INET, SOCK_STREAM, 0));
        socklen_t len = sizeof(addr);
        if (listener.fd < 0 || !nonblocking(listener.fd) ||
            bind(listener.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            getsockname(listener.fd, reinterpret_cast<sockaddr *>(&addr), &len) != 0 ||
            !lan_address(addr.sin_addr) || addr.sin_port == 0 || listen(listener.fd, 1) != 0)
            return fail("Could not listen on the LAN address.");
        std::string uri = pairing_uri(addr, key);
        if (uri.empty())
            return fail("Could not prepare the phone pairing code.");
        const auto expiry = Clock::now() + kPairWindow;
        publish(RemotePhase::pairing, "Scan with your phone. This code expires in 90 seconds.",
                std::move(uri));
        unsigned attempts = 0;
        while (attempts < kMaxAttempts && wait_for(listener.fd, POLLIN, expiry))
        {
            sockaddr_in peer{};
            len = sizeof(peer);
            Socket phone(accept(listener.fd, reinterpret_cast<sockaddr *>(&peer), &len));
            if (phone.fd < 0)
            {
                if (errno == EINTR || errno == EWOULDBLOCK || errno == EAGAIN)
                    continue;
                return fail("Could not accept a local connection.");
            }
            ++attempts;
            if (peer.sin_family != AF_INET || !lan_address(peer.sin_addr) || !nonblocking(phone.fd))
                continue;
#ifdef SO_NOSIGPIPE
            const int one = 1;
            if (setsockopt(phone.fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0)
                return fail("Could not initialize the local connection.");
#endif
            std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(ctx.get()), SSL_free);
            if (!ssl || SSL_set_fd(ssl.get(), phone.fd) != 1 ||
                SSL_set_app_data(ssl.get(), &key) != 1)
                return fail("Could not initialize the secure connection.");
            if (!tls_io(ssl.get(), std::min(expiry, Clock::now() + kHandshake),
                        [&] { return SSL_accept(ssl.get()); }))
                continue;
            // Only a completed mutual handshake consumes the QR. The listening socket,
            // including any queued second phone, goes away for the rest of this pairing.
            listener.close();
            SSL_set_app_data(ssl.get(), nullptr);
            key.erase();
            publish(RemotePhase::connected, "One phone connected. Stop to revoke access.");
            const char *ended = commands(ssl.get(), control);
            publish(RemotePhase::off, ended);
            SSL_shutdown(ssl.get()); // Revoke before the best-effort, nonblocking close_notify.
            return;
        }
        if (attempts == kMaxAttempts)
            return fail(
                "Pairing closed after unsuccessful connections. Start again for a new code.");
        publish(RemotePhase::off, "Pairing expired. Start again for a new code.");
    }
};

VoiceRemote::VoiceRemote() : impl_(std::make_unique<Impl>())
{
}
VoiceRemote::~VoiceRemote()
{
    stop();
}

VoiceRemote &VoiceRemote::instance()
{
    static VoiceRemote remote;
    return remote;
}

void VoiceRemote::start()
{
    auto &self = *impl_;
    std::lock_guard lifecycle(self.lifecycle);
    {
        std::lock_guard hold(self.state_lock);
        if (self.state.phase == RemotePhase::pairing || self.state.phase == RemotePhase::connected)
            return;
    }
    if (self.joinable)
        pthread_join(self.thread, nullptr);
    self.lease = std::make_shared<std::atomic<bool>>(true);
    self.joinable = false;
    self.publish(RemotePhase::pairing, "Preparing a one-time pairing code...");
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0)
    {
        auto run = [](void *arg) -> void *
        {
            auto &worker = *static_cast<Impl *>(arg);
            worker.serve();
            worker.lease->store(false);
            return nullptr;
        };
        self.joinable = pthread_attr_setstacksize(&attr, 1 << 20) == 0 &&
                        pthread_create(&self.thread, &attr, run, &self) == 0;
        pthread_attr_destroy(&attr);
    }
    if (!self.joinable)
        self.publish(RemotePhase::failed, "Could not start the phone pairing worker.");
}

void VoiceRemote::stop()
{
    auto &self = *impl_;
    std::lock_guard lifecycle(self.lifecycle);
    {
        std::lock_guard hold(self.state_lock);
        if (self.lease)
            self.lease->store(false); // Cancel queued actions before waiting for socket teardown.
        OPENSSL_cleanse(self.state.pairing_uri.data(), self.state.pairing_uri.size());
        self.state = {RemotePhase::off, {}, kOff};
    }
    if (self.joinable)
    {
        pthread_join(self.thread, nullptr);
        self.joinable = false;
    }
    self.lease.reset();
}

RemoteStatus VoiceRemote::status() const
{
    std::lock_guard hold(impl_->state_lock);
    return impl_->state;
}
} // namespace dc::foreground
#endif
