// ps5-discord - DAVE end-to-end encryption for the Go Live stream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "stream/stream_dave.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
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

std::uint16_t be16(const std::uint8_t *p)
{
    return std::uint16_t((std::uint16_t(p[0]) << 8) | p[1]);
}

} // namespace

struct StreamDave::Impl
{
    struct Pending
    {
        bool used = false;
        std::uint16_t id = 0;
        int version = 0;
    };

    std::mutex mu;
    std::unique_ptr<dave::mls::ISession> mls;
    std::unique_ptr<dave::IEncryptor> enc;
    int protocol_version = 0;
    int active_version = 0;
    std::uint64_t group_id = 0;
    std::string self;
    std::uint32_t video_ssrc = 0;
    std::uint32_t audio_ssrc = 0;
    std::set<std::string> recognized;
    std::array<Pending, 16> pending{};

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

    void pending_set(std::uint16_t id, int version)
    {
        for (auto &slot : pending)
        {
            if (slot.used && slot.id == id)
            {
                slot.version = version;
                return;
            }
        }
        for (auto &slot : pending)
        {
            if (!slot.used)
            {
                slot.used = true;
                slot.id = id;
                slot.version = version;
                return;
            }
        }
    }

    bool pending_take(std::uint16_t id, int *version)
    {
        for (auto &slot : pending)
        {
            if (slot.used && slot.id == id)
            {
                *version = slot.version;
                slot.used = false;
                return true;
            }
        }
        return false;
    }

    void set_ratchet(int version)
    {
        if (version == 0 || !mls)
        {
            enc->SetPassthroughMode(true);
            active_version = 0;
            std::printf("[stream] DAVE passthrough (v0)\n");
            return;
        }
        auto ratchet = mls->GetKeyRatchet(self);
        if (!ratchet)
        {
            std::printf("[stream] DAVE has no self key ratchet yet\n");
            return;
        }
        enc->SetKeyRatchet(std::move(ratchet));
        enc->SetPassthroughMode(false);
        active_version = version;
        std::printf("[stream] DAVE active (v%d)\n", version);
    }

    std::vector<std::uint8_t> reinit()
    {
        std::memset(pending.data(), 0, sizeof(Pending) * pending.size());
        if (protocol_version > 0)
        {
            ensure_session();
            std::shared_ptr<::mlspp::SignaturePrivateKey> key;
            mls->Init(dave::ProtocolVersion(protocol_version), group_id, self, key);
            return mls->GetMarshalledKeyPackage();
        }
        if (mls)
        {
            mls->Reset();
        }
        enc->SetPassthroughMode(true);
        active_version = 0;
        return {};
    }
};

StreamDave::StreamDave() : impl_(new Impl)
{
    impl_->enc = dave::CreateEncryptor();
    if (impl_->enc)
    {
        impl_->enc->SetPassthroughMode(true);
    }
}

StreamDave::~StreamDave() = default;

std::vector<std::uint8_t> StreamDave::init(int version, std::uint64_t group_id,
                                           const std::string &self_user_id,
                                           std::uint32_t video_ssrc, std::uint32_t audio_ssrc)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->protocol_version = version;
    impl_->group_id = group_id;
    impl_->self = self_user_id;
    impl_->video_ssrc = video_ssrc;
    impl_->audio_ssrc = audio_ssrc;
    if (!impl_->enc)
    {
        return {};
    }
    if (video_ssrc != 0)
    {
        impl_->enc->AssignSsrcToCodec(video_ssrc, dave::Codec::H264);
    }
    if (audio_ssrc != 0)
    {
        impl_->enc->AssignSsrcToCodec(audio_ssrc, dave::Codec::Opus);
    }
    impl_->enc->SetPassthroughMode(true);
    impl_->active_version = 0;
    return impl_->reinit();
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
    impl_->ensure_session();
    if (auto commit = impl_->mls->ProcessProposals(std::vector<std::uint8_t>(data, data + len),
                                                   impl_->recognized_with_self()))
    {
        return *commit;
    }
    return {};
}

StreamDave::Transition StreamDave::on_commit(const std::uint8_t *data, std::size_t len)
{
    Transition out;
    if (data == nullptr || len < 2)
    {
        return out;
    }
    out.id = be16(data);
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->mls || len == 2)
    {
        out.invalid = true;
        return out;
    }
    const auto roster = impl_->mls->ProcessCommit(std::vector<std::uint8_t>(data + 2, data + len));
    if (std::holds_alternative<dave::ignored_t>(roster))
    {
        return out;
    }
    if (!std::holds_alternative<dave::RosterMap>(roster))
    {
        out.invalid = true;
        return out;
    }
    if (out.id == 0)
    {
        impl_->set_ratchet(impl_->protocol_version);
    }
    else
    {
        impl_->pending_set(out.id, impl_->protocol_version);
        out.ready = true;
    }
    return out;
}

StreamDave::Transition StreamDave::on_welcome(const std::uint8_t *data, std::size_t len)
{
    Transition out;
    if (data == nullptr || len < 2)
    {
        return out;
    }
    out.id = be16(data);
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->ensure_session();
    const auto roster = impl_->mls->ProcessWelcome(std::vector<std::uint8_t>(data + 2, data + len),
                                                   impl_->recognized_with_self());
    if (!roster)
    {
        out.invalid = true;
        return out;
    }
    if (out.id == 0)
    {
        impl_->set_ratchet(impl_->protocol_version);
    }
    else
    {
        impl_->pending_set(out.id, impl_->protocol_version);
        out.ready = true;
    }
    return out;
}

bool StreamDave::prepare_transition(std::uint16_t id, int version)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    impl_->pending_set(id, version);
    if (version == 0 && impl_->enc)
    {
        impl_->enc->SetPassthroughMode(true);
    }
    if (id != 0)
    {
        return true;
    }
    impl_->protocol_version = version;
    impl_->set_ratchet(version);
    return false;
}

void StreamDave::execute_transition(std::uint16_t id)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    int version = impl_->protocol_version;
    if (impl_->pending_take(id, &version))
    {
        impl_->protocol_version = version;
        impl_->set_ratchet(version);
    }
}

std::vector<std::uint8_t> StreamDave::prepare_epoch(int epoch, int version)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (epoch != 1)
    {
        return {};
    }
    impl_->protocol_version = version;
    return impl_->reinit();
}

std::vector<std::uint8_t> StreamDave::encrypt(bool video, std::uint32_t ssrc,
                                              const std::uint8_t *frame, std::size_t len)
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    if (!impl_->enc || frame == nullptr || len == 0)
    {
        return {};
    }
    const auto media = video ? dave::MediaType::Video : dave::MediaType::Audio;
    std::vector<std::uint8_t> out(impl_->enc->GetMaxCiphertextByteSize(media, len));
    std::size_t written = 0;
    if (impl_->enc->Encrypt(media, ssrc, dave::MakeArrayView(frame, len),
                            dave::MakeArrayView(out.data(), out.size()),
                            &written) != dave::IEncryptor::Success)
    {
        return {};
    }
    out.resize(written);
    return out;
}

int StreamDave::active_version() const
{
    std::lock_guard<std::mutex> hold(impl_->mu);
    return impl_->active_version;
}

} // namespace dc::stream
