// PSCord - Own a single cancellable viewer worker and its latest decoded frame.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/watch_session.hpp"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <utility>

namespace dc::stream
{
struct WatchSession::Impl
{
    mutable std::mutex lock;
    std::condition_variable wake;
    std::optional<WatchTarget> queued;
    std::uint64_t generation = 0;
    bool stopping = false;
    bool launched = false;
    pthread_t worker{};
    WatchSnapshot status;

    void invalidate()
    {
        ++generation;
        queued.reset();
        status.frame.reset();
        ++status.revision;
    }

    static void *thread_main(void *user)
    {
        static_cast<Impl *>(user)->run();
        return nullptr;
    }

    void run()
    {
        for (;;)
        {
            WatchTarget target;
            std::uint64_t serial = 0;
            {
                std::unique_lock hold(lock);
                wake.wait(hold, [&] { return stopping || queued.has_value(); });
                if (stopping)
                    return;
                target = std::move(*queued);
                queued.reset();
                serial = generation;
            }
            const WatchCallbacks callbacks{
                [this, serial]
                {
                    std::lock_guard hold(lock);
                    return !stopping && serial == generation;
                },
                [this, serial](WatchFrame frame)
                {
                    if (frame.width <= 0 || frame.height <= 0 || frame.width > 4096 ||
                        frame.height > 4096 ||
                        frame.rgba.size() != std::size_t(frame.width) * frame.height * 4)
                        return;
                    std::lock_guard hold(lock);
                    if (stopping || serial != generation || status.paused)
                        return;
                    status.frame = std::make_shared<const WatchFrame>(std::move(frame));
                    status.phase = WatchPhase::playing;
                    ++status.revision;
                }};
            auto detail = run_watch_media(target, callbacks);
            std::lock_guard hold(lock);
            if (!stopping && generation == serial)
            {
                invalidate();
                status.phase = WatchPhase::failed;
                status.detail = detail.empty() ? "Stream disconnected." : std::move(detail);
                status.paused = false;
            }
        }
    }
};

WatchSession::WatchSession() : impl_(new Impl)
{
}

WatchSession::~WatchSession()
{
    {
        std::lock_guard hold(impl_->lock);
        impl_->stopping = true;
        impl_->invalidate();
    }
    impl_->wake.notify_one();
    if (impl_->launched)
        pthread_join(impl_->worker, nullptr);
}

WatchSession &WatchSession::instance()
{
    static WatchSession viewer;
    return viewer;
}

void WatchSession::select(std::string name)
{
    std::lock_guard hold(impl_->lock);
    impl_->invalidate();
    impl_->status.name = std::move(name);
    impl_->status.phase = WatchPhase::waiting;
    impl_->status.detail.clear();
    impl_->status.paused = false;
}

void WatchSession::wait_for_server()
{
    std::lock_guard hold(impl_->lock);
    impl_->invalidate();
    impl_->status.phase = WatchPhase::waiting;
    impl_->status.detail.clear();
}

void WatchSession::start(WatchTarget target)
{
    std::lock_guard hold(impl_->lock);
    impl_->invalidate();
    if (!impl_->launched)
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 1024 * 1024); // DAVE/MLS and the video decoder.
        impl_->launched =
            pthread_create(&impl_->worker, &attr, Impl::thread_main, impl_.get()) == 0;
        pthread_attr_destroy(&attr);
        if (!impl_->launched)
        {
            impl_->status.phase = WatchPhase::failed;
            impl_->status.detail = "Could not start the stream viewer.";
            return;
        }
    }
    impl_->queued = std::move(target);
    impl_->status.phase = WatchPhase::connecting;
    impl_->status.detail.clear();
    impl_->wake.notify_one();
}

void WatchSession::set_paused(bool paused)
{
    std::lock_guard hold(impl_->lock);
    if (impl_->status.paused != paused)
    {
        impl_->status.paused = paused;
        impl_->status.frame.reset();
        ++impl_->status.revision;
    }
}

void WatchSession::close(WatchPhase phase, std::string detail)
{
    std::lock_guard hold(impl_->lock);
    impl_->invalidate();
    impl_->status.phase = phase;
    impl_->status.detail = std::move(detail);
    impl_->status.paused = false;
    if (phase == WatchPhase::idle)
        impl_->status.name.clear();
}

WatchSnapshot WatchSession::snapshot() const
{
    std::lock_guard hold(impl_->lock);
    return impl_->status;
}
} // namespace dc::stream
