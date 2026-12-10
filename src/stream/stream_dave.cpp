// ps5-discord - DAVE end-to-end encryption for the Go Live stream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/stream_dave.hpp"
#include "stream/dave_frame.hpp"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <optional>
#include <set>
#include <utility>
#include <variant>

#include <dave/dave_interfaces.h>
#include <dave/version.h>

namespace dc::stream
{

namespace dave = discord::dave;

namespace
{

constexpr std::size_t kMaxPendingTransitions = 16;

std::uint16_t be16(const std::uint8_t *p)
{
    return std::uint16_t((std::uint16_t(p[0]) << 8) | p[1]);
}

} // namespace

struct StreamDave::Impl
{
    struct Pending
    {
        std::uint16_t id;
        int version;
        std::unique_ptr<dave::IKeyRatchet> key;
    };

    std::mutex mu;
    std::unique_ptr<dave::mls::ISession> mls;
    std::unique_ptr<dave::IEncryptor> enc;
    int group_version = 0;
    std::optional<int> active;
    std::uint64_t group_id = 0;
    std::string self;
    std::string publisher;
    std::unique_ptr<dave::IKeyRatchet> viewer_ratchet;
    std::uint32_t video_ssrc = 0;
    std::uint32_t audio_ssrc = 0;
    std::set<std::string> recognized;
    bool initialized = false;
    std::vector<Pending> pending;

    void ensure_session()
    {
        if (!mls)
        {
            mls = dave::mls::CreateSession(
                nullptr, "", [](std::string const &source, std::string const &reason)
                { std::printf("[stream] MLS failure %s: %s\n", source.c_str(), reason.c_str()); });
        }
    }

    std::set<std::string> recognized_with_self() const
    {
        std::set<std::string> users = recognized;
        users.insert(self);
        return users;
    }

    auto find(std::uint16_t id)
    {
        return std::find_if(pending.begin(), pending.end(),
                            [id](const Pending &item) { return item.id == id; });
    }

    void suspend()
    {
        active.reset();
        viewer_ratchet.reset();
        if (enc)
        {
            enc->SetPassthroughMode(false);
            enc->SetKeyRatchet(nullptr);
        }
    }

    Transition invalid(std::uint16_t id)
    {
        // A failed MLS operation cannot authorize either an old key or plaintext.
        suspend();
        pending.clear();
        return {id, Change::invalid};
    }

    Transition activate(Pending next)
    {
        if (next.version != 0 && !next.key)
        {
            suspend();
            return {next.id, Change::waiting};
        }
        if (next.version == 0)
        {
            if (mls)
                mls->Reset();
            group_version = 0;
            pending.clear();
        }
        if (publisher.empty())
        {
            enc->SetKeyRatchet(std::move(next.key));
            enc->SetPassthroughMode(next.version == 0);
        }
        else
            viewer_ratchet = std::move(next.key);
        active = next.version;
        std::printf("[stream] DAVE active (v%d)\n", next.version);
        return {next.id, Change::active};
    }

    Transition prepare(std::uint16_t id, int version, std::unique_ptr<dave::IKeyRatchet> key)
    {
        if (id == 0)
        {
            pending.clear();
            return activate({id, version, std::move(key)});
        }
        // Capture the ratchet now: another accepted commit can advance MLS
        // before this particular transition ID is executed.
        const auto existing = find(id);
        if (existing != pending.end())
        {
            if (existing->version != version)
                return invalid(id);
            if (existing->key || version == 0 || !key)
                return {id, Change::ignored};
            // Order by when the ratchet was captured, not when the ID first arrived.
            pending.erase(existing);
        }
        if (pending.size() == kMaxPendingTransitions)
            return invalid(id);
        const bool ready = version == 0 || bool(key);
        pending.push_back({id, version, std::move(key)});
        return {id, ready ? Change::ready : Change::ignored};
    }

    Transition prepared_group(std::uint16_t id)
    {
        auto key = mls->GetKeyRatchet(publisher.empty() ? self : publisher);
        if (!key)
            return invalid(id);
        return prepare(id, group_version, std::move(key));
    }

    std::vector<std::uint8_t> new_group()
    {
        pending.clear();
        ensure_session();
        std::shared_ptr<::mlspp::SignaturePrivateKey> key;
        mls->Init(dave::ProtocolVersion(group_version), group_id, self, key);
        return mls->GetMarshalledKeyPackage();
    }
};

StreamDave::StreamDave() : impl_(new Impl)
{
    impl_->enc = dave::CreateEncryptor();
}

StreamDave::~StreamDave() = default;

int StreamDave::max_version()
{
    return dave::MaxSupportedProtocolVersion();
}

std::vector<std::uint8_t> StreamDave::init(int version, std::uint64_t group_id,
                                           const std::string &self_user_id,
                                           std::uint32_t video_ssrc, std::uint32_t audio_ssrc)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->enc)
        return {};
    impl_->suspend();
    impl_->pending.clear();
    impl_->initialized = false;
    if (version < 0 || version > max_version() || (version > 0 && !group_id) ||
        self_user_id.empty() || !audio_ssrc || !video_ssrc || audio_ssrc == video_ssrc)
        return {};
    impl_->initialized = true;
    impl_->group_version = version;
    impl_->group_id = group_id;
    impl_->self = self_user_id;
    impl_->publisher.clear();
    impl_->video_ssrc = video_ssrc;
    impl_->audio_ssrc = audio_ssrc;
    impl_->enc->AssignSsrcToCodec(video_ssrc, dave::Codec::H264);
    impl_->enc->AssignSsrcToCodec(audio_ssrc, dave::Codec::Opus);
    if (version > 0)
        return impl_->new_group();
    impl_->activate({0, 0, nullptr});
    return {};
}

std::vector<std::uint8_t> StreamDave::init_viewer(int version, std::uint64_t group_id,
                                                  const std::string &self_user_id,
                                                  const std::string &publisher)
{
    std::lock_guard hold(impl_->mu);
    impl_->suspend();
    impl_->pending.clear();
    impl_->initialized = false;
    if (version <= 0 || version > max_version() || !group_id || self_user_id.empty() ||
        publisher.empty() || publisher == self_user_id)
        return {};
    impl_->initialized = true;
    impl_->group_version = version;
    impl_->group_id = group_id;
    impl_->self = self_user_id;
    impl_->publisher = publisher;
    impl_->recognized.insert(publisher);
    return impl_->new_group();
}

std::unique_ptr<dave::IKeyRatchet> StreamDave::take_viewer_ratchet()
{
    std::lock_guard hold(impl_->mu);
    return std::move(impl_->viewer_ratchet);
}

void StreamDave::add_user(const std::string &user_id)
{
    if (user_id.empty())
    {
        return;
    }
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->recognized.insert(user_id);
}

void StreamDave::remove_user(const std::string &user_id)
{
    if (user_id.empty())
    {
        return;
    }
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->recognized.erase(user_id);
}

void StreamDave::set_external_sender(const std::uint8_t *data, std::size_t len)
{
    if (data == nullptr || len == 0)
    {
        return;
    }
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->ensure_session();
    impl_->mls->SetExternalSender(std::vector<std::uint8_t>(data, data + len));
    std::printf("[stream] DAVE external sender set (%zu bytes)\n", len);
}

std::vector<std::uint8_t> StreamDave::proposals(const std::uint8_t *data, std::size_t len)
{
    if (data == nullptr || len == 0)
    {
        return {};
    }
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || impl_->group_version <= 0 || !impl_->mls)
        return {};
    if (auto commit = impl_->mls->ProcessProposals(std::vector<std::uint8_t>(data, data + len),
                                                   impl_->recognized_with_self()))
    {
        return std::move(*commit);
    }
    return {};
}

StreamDave::Transition StreamDave::on_commit(const std::uint8_t *data, std::size_t len)
{
    if (data == nullptr || len < 2)
        return {};
    const auto id = be16(data);
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || impl_->group_version <= 0 || !impl_->mls)
        return {};
    if (len == 2)
        return impl_->invalid(id);
    const auto roster = impl_->mls->ProcessCommit(std::vector<std::uint8_t>(data + 2, data + len));
    if (std::holds_alternative<dave::ignored_t>(roster))
        return {};
    if (!std::holds_alternative<dave::RosterMap>(roster))
        return impl_->invalid(id);
    return impl_->prepared_group(id);
}

StreamDave::Transition StreamDave::on_welcome(const std::uint8_t *data, std::size_t len)
{
    if (data == nullptr || len < 2)
        return {};
    const auto id = be16(data);
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || impl_->group_version <= 0 || !impl_->mls)
        return {};
    if (len == 2)
        return impl_->invalid(id);
    const auto roster = impl_->mls->ProcessWelcome(std::vector<std::uint8_t>(data + 2, data + len),
                                                   impl_->recognized_with_self());
    if (!roster)
        return impl_->invalid(id);
    return impl_->prepared_group(id);
}

StreamDave::Transition StreamDave::prepare_transition(std::uint16_t id, int version)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || version < 0 || version > max_version() ||
        (version > 0 && version != impl_->group_version))
        return {};
    auto key =
        version > 0 && impl_->mls
            ? impl_->mls->GetKeyRatchet(impl_->publisher.empty() ? impl_->self : impl_->publisher)
            : nullptr;
    return impl_->prepare(id, version, std::move(key));
}

StreamDave::Transition StreamDave::execute_transition(std::uint16_t id)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    const auto it = impl_->find(id);
    if (it == impl_->pending.end())
        return {};
    auto next = std::move(*it);
    // A delayed execute must not restore an older epoch and restart its nonces.
    impl_->pending.erase(impl_->pending.begin(), it + 1);
    return impl_->activate(std::move(next));
}

std::vector<std::uint8_t> StreamDave::prepare_epoch(std::uint64_t epoch, int version)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || !impl_->group_id || !epoch || version <= 0 ||
        version > max_version())
        return {};
    if (epoch == 1)
    {
        impl_->group_version = version;
        return impl_->new_group();
    }
    if (impl_->mls && impl_->group_version > 0)
    {
        impl_->group_version = version;
        impl_->mls->SetProtocolVersion(dave::ProtocolVersion(version));
    }
    return {};
}

std::vector<std::uint8_t> StreamDave::recover()
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->initialized || impl_->group_version <= 0)
        return {};
    impl_->suspend();
    return impl_->new_group();
}

std::vector<std::uint8_t> StreamDave::encrypt(bool video, std::uint32_t ssrc,
                                              const std::uint8_t *frame, std::size_t len)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->active || !impl_->publisher.empty() ||
        ssrc != (video ? impl_->video_ssrc : impl_->audio_ssrc))
        return {};
    return protect_frame(*impl_->enc, video, ssrc, frame, len);
}

int StreamDave::active_version() const
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    return impl_->active.value_or(0);
}

} // namespace dc::stream
