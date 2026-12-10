// PSCord - Drive the foreground release checker with scripted GitHub HTTP replies.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "foreground/release_check.hpp"

#include "dc/net/tls.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace dc::foreground
{
struct ReleaseCheckFixture final : ReleaseCheck
{
    void expire_cooldown()
    {
        std::lock_guard lock(lock_);
        next_request_ = std::chrono::steady_clock::now();
    }
};
} // namespace dc::foreground

namespace
{
using namespace std::chrono_literals;
using dc::foreground::CheckPhase;
using dc::foreground::CheckStatus;
using dc::foreground::ReleaseCheck;
using dc::foreground::ReleaseCheckFixture;

constexpr char kVersion[] = "01.000.034";
constexpr char kInstalled[] = "01.000.034-foreground.9";
constexpr char kNext[] = "01.000.034-foreground.10";
constexpr char kDownload[] = "https://github.com/DanBudszzz/pscord/releases/download/";
constexpr char kPages[] = "https://github.com/DanBudszzz/pscord/releases/tag/";

struct Reply
{
    std::string wire;
    size_t fragment;
    long end;
};

struct Call
{
    std::string host, request;
    uint16_t port;
    size_t received;
};

std::mutex wire_lock;
std::condition_variable gate;
bool paused = false, reading = false;
std::vector<Reply> script;
std::vector<Call> calls;

class ForegroundRelease : public ::testing::Test
{
    void SetUp() override
    {
        std::lock_guard lock(wire_lock);
        calls.clear();
        script.clear();
        paused = reading = false;
    }
};

void reply(std::string wire, size_t fragment = 8192, long end = 0)
{
    std::lock_guard lock(wire_lock);
    script.push_back({std::move(wire), fragment, end});
}

std::string framed(const std::string &json)
{
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(json.size()) + "\r\n\r\n" + json;
}

std::string manifest(const std::string &tag = kInstalled)
{
    return R"({"edition":"foreground","channel":"prerelease","contentVersion":"01.000.034","releaseTag":")" +
           tag + "\"}";
}

std::string asset(const std::string &tag, const std::string &name)
{
    return "{\"name\":\"" + name + R"(","state":"uploaded","size":150,"browser_download_url":")" +
           kDownload + tag + "/" + name + "\"}";
}

std::string release(const std::string &tag)
{
    return "{\"tag_name\":\"" + tag +
           R"(","draft":false,"prerelease":true,"published_at":"2026-01-01T00:00:00Z","html_url":"https://example.invalid/notes","assets":[)" +
           asset(tag, "PPSA99190.zip") + "," + asset(tag, "SHA256SUMS") + "]}";
}

std::string replace(std::string text, const std::string &from, const std::string &to)
{
    const auto pos = text.find(from);
    EXPECT_NE(pos, text.npos) << from;
    if (pos != text.npos)
        text.replace(pos, from.size(), to);
    return text;
}

CheckStatus finished(ReleaseCheck &check)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    for (;;)
    {
        auto state = check.status();
        if (state.phase != CheckPhase::checking || std::chrono::steady_clock::now() >= deadline)
            return state;
        std::this_thread::sleep_for(1ms);
    }
}

CheckStatus run_check()
{
    ReleaseCheckFixture check;
    check.configure(kVersion, manifest());
    EXPECT_TRUE(check.request());
    return finished(check);
}

void expect_failed(const CheckStatus &state)
{
    EXPECT_EQ(state.phase, CheckPhase::failed) << state.message;
    EXPECT_FALSE(state.message.empty());
    EXPECT_TRUE(state.release_page.empty());
}

bool at_read()
{
    std::unique_lock lock(wire_lock);
    return gate.wait_for(lock, 2s, [] { return reading; });
}

void set_pause(bool pause)
{
    std::lock_guard lock(wire_lock);
    paused = pause;
    gate.notify_all();
}
} // namespace

// Substitute at the TLS boundary: the checker, HTTP framing, read limits and request headers
// are production code. No fixture contacts a host or needs OpenSSL.
namespace dc::net
{
TlsStream::~TlsStream() = default;

bool TlsStream::connect(const std::string &host, uint16_t port, int)
{
    std::lock_guard lock(wire_lock);
    fd_ = int(calls.size());
    calls.push_back({host, {}, port, 0});
    if (size_t(fd_) < script.size())
        return true;
    ADD_FAILURE() << "Unscripted connection to " << host;
    return false;
}

bool TlsStream::write_all(const void *data, size_t len)
{
    std::lock_guard lock(wire_lock);
    calls[fd_].request.append(static_cast<const char *>(data), len);
    return true;
}

long TlsStream::read(void *data, size_t cap)
{
    std::unique_lock lock(wire_lock);
    if (paused)
    {
        reading = true;
        gate.notify_all();
        if (!gate.wait_for(lock, 3s, [] { return !paused; }))
            return -1;
    }
    const auto &r = script[fd_];
    auto &offset = calls[fd_].received;
    const size_t n = std::min({cap, r.fragment, r.wire.size() - offset});
    if (n == 0)
        return r.end;
    std::memcpy(data, r.wire.data() + offset, n);
    offset += n;
    return long(n);
}
} // namespace dc::net

namespace
{
TEST_F(ForegroundRelease, RequiresMatchingLocalEditionChannelContentVersionAndCanonicalTag)
{
    ReleaseCheckFixture check;
    EXPECT_EQ(check.status().phase, CheckPhase::idle);
    EXPECT_FALSE(check.request());
    const std::string ok = manifest();
    for (const auto &bad :
         {replace(ok, "\"foreground\"", "\"full\""), replace(ok, "prerelease", "stable"),
          manifest("01.000.035-foreground.1"), replace(ok, kVersion, "01.000.033"),
          manifest("v01.000.034-foreground.1"), manifest("01.000.034-foreground.01"),
          manifest("01.000.034-foreground.0"), manifest("01.000.034-foreground.1-extra"),
          manifest(kVersion), manifest("01.000.034-foreground.1\\u0000tail"),
          replace(ok, "{", R"({"edition":"foreground",)"), std::string("{}"),
          std::string("{broken"), ok + std::string(16384, ' ')})
    {
        SCOPED_TRACE(bad.substr(0, 150));
        check.configure(kVersion, bad);
        EXPECT_FALSE(check.request());
        expect_failed(check.status());
    }
    check.configure("01.000.033", ok);
    EXPECT_FALSE(check.request());
    check.configure(kVersion, ok);
    EXPECT_EQ(check.status().phase, CheckPhase::idle);
    EXPECT_TRUE(calls.empty());
}

TEST_F(ForegroundRelease, SameContentHigherIterationUsesOnlyAnonymousFeedAndDerivedPhonePage)
{
    const auto page = "[" + release(kNext) + "," + release(kInstalled) + "]";
    reply(replace(framed(page), "\r\nContent-Length:",
                  "\r\nLink: <https://example.invalid/feed>; rel=\"next\"\r\nContent-Length:"),
          7);
    reply("HTTP/1.1 200 OK\r\nTransfer-Encoding: "
          "Chunked\r\n\r\n1;ext=a\r\n[\r\n1\r\n]\r\n0\r\nX-End: yes\r\n\r\n",
          1);
    const auto state = run_check();
    EXPECT_EQ(state.phase, CheckPhase::newer) << state.message;
    EXPECT_EQ(state.release_page, std::string(kPages) + kNext);
    ASSERT_EQ(calls.size(), 2u);
    for (size_t i = 0; i < calls.size(); ++i)
    {
        const auto &call = calls[i];
        EXPECT_EQ(call.host, "api.github.com");
        EXPECT_EQ(call.port, 443);
        EXPECT_TRUE(call.request.starts_with(
            "GET /repos/DanBudszzz/pscord/releases?per_page=25&page=" + std::to_string(i + 1) +
            " HTTP/1.1\r\n"));
        EXPECT_TRUE(call.request.ends_with("\r\n\r\n"));
        EXPECT_NE(call.request.find("User-Agent: PSCord\r\n"), call.request.npos);
        EXPECT_EQ(call.request.find("Authorization"), call.request.npos);
        EXPECT_EQ(call.request.find("Cookie"), call.request.npos);
        EXPECT_EQ(call.request.find("discord"), call.request.npos);
    }
}

TEST_F(ForegroundRelease, VersionFirstThenNumericIterationAcrossUnorderedPages)
{
    const std::string best = "01.001.002-foreground.2";
    reply(framed("[" + release(best) + "," + release("01.001.002-foreground.1") + "]"));
    reply(framed("[" + release("01.000.999-foreground.999999999999999999999") + "," +
                 release(kNext) + "]"));
    reply(framed("[]"));
    EXPECT_EQ(run_check().release_page, std::string(kPages) + best);
}

TEST_F(ForegroundRelease, DiscoversThe036PreviewFromThePreviousForegroundBuild)
{
    const std::string next = "01.000.036-foreground.1";
    reply(framed("[" + release(next) + "]"));
    reply(framed("[]"));
    ReleaseCheckFixture check;
    check.configure("01.000.035",
                    replace(manifest("01.000.035-foreground.1"), kVersion, "01.000.035"));
    ASSERT_TRUE(check.request());
    const auto state = finished(check);
    ASSERT_EQ(state.phase, CheckPhase::newer) << state.message;
    EXPECT_EQ(state.release_page, std::string(kPages) + next);
}

TEST_F(ForegroundRelease, CompleteSameOrOlderFeedIsCurrentWithoutAQRDestination)
{
    for (const auto *tag : {kInstalled, "01.000.034-foreground.8", "01.000.033-foreground.999"})
    {
        reply(framed("[" + release(tag) + "]"));
        reply(framed("[]"));
        const auto state = run_check();
        EXPECT_EQ(state.phase, CheckPhase::current) << state.message;
        EXPECT_TRUE(state.release_page.empty());
    }
}

TEST_F(ForegroundRelease, NoFullReleaseDraftUnpublishedOrLookalikeFallback)
{
    const auto draft = replace(release(kNext), "\"draft\":false", "\"draft\":true");
    const auto full =
        replace(release("09.999.999-foreground.1"), "\"prerelease\":true", "\"prerelease\":false");
    reply(framed("[" + release("01.000.033") + "," + draft + "," + full + "," +
                 release("01.000.099-foreground.01") + "," +
                 release("01.000.099-foreground.1-beta") + "]"));
    reply(framed("[]"));
    expect_failed(run_check());

    reply(framed("[" + replace(release(kNext), "\"2026-01-01T00:00:00Z\"", "null") + "]"));
    reply(framed("[]"));
    expect_failed(run_check());
}

TEST_F(ForegroundRelease, IncompleteOrHostileNewestAssetsNeverExposeALinkOrClaimCurrent)
{
    const auto good = release(kNext);
    const std::string zip = std::string(kDownload) + kNext + "/PPSA99190.zip";
    const std::string sums = std::string(kDownload) + kNext + "/SHA256SUMS";
    for (const auto &bad :
         {replace(good, zip, "https://example.invalid/PPSA99190.zip"),
          replace(good, sums, sums + "\\u0000tail"),
          replace(good, zip, std::string(kDownload) + kInstalled + "/PPSA99190.zip"),
          replace(good, sums, "https://github.com/DanBudszzz/other/releases/download/SHA256SUMS"),
          replace(good, zip, zip + "?elsewhere"), replace(good, "uploaded", "open"),
          replace(good, "\"size\":150", "\"size\":0"),
          replace(good, "," + asset(kNext, "SHA256SUMS"), ""),
          replace(good, asset(kNext, "PPSA99190.zip"), asset(kNext, "SHA256SUMS")),
          replace(good, "]}", "," + asset(kNext, "PPSA99190.zip") + "]}")})
    {
        SCOPED_TRACE(bad);
        reply(framed("[" + release(kInstalled) + "," + bad + "]"));
        reply(framed("[]"));
        expect_failed(run_check());
    }
}

TEST_F(ForegroundRelease, InterruptedOrMalformedTerminalPageNeverCompletesAnEarlierResult)
{
    for (const auto &raw :
         {std::string("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n[]"),
          std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n[]\r\n"),
          std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n[]\r\n0\r\n"),
          std::string(
              "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n[]"),
          std::string(
              "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Range: bytes 0-1/7\r\n\r\n[]"),
          std::string("HTTP/1.1 200 OK\r\n\r\n[]"), framed("[{}]"), framed("[]junk"), framed("{}"),
          std::string("HTTP/1.1 302 Found\r\nLocation: https://example.invalid/feed\r\n\r\n"),
          std::string("HTTP/1.1 429 Too Many Requests\r\n\r\n")})
    {
        SCOPED_TRACE(raw);
        reply(framed("[" + release(kInstalled) + "]"));
        reply(raw, 3, -1);
        expect_failed(run_check());
    }
    reply(framed("[" + release(kNext) + "]"));
    reply("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n[]", 2); // Orderly but early TLS close.
    expect_failed(run_check());
    reply(framed("[" + release(kInstalled) + "]"));
    reply(framed("[]") + "extra bytes in the same reply");
    expect_failed(run_check());
}

TEST_F(ForegroundRelease, StopsAtPageAndEntryLimitsAndRejectsRepeatedPages)
{
    for (int i = 1; i <= 4; ++i)
        reply(framed("[" + release("01.000.033-foreground." + std::to_string(i)) + "]"));
    expect_failed(run_check());
    EXPECT_EQ(calls.size(), 4u);

    reply(framed("[" + release(kInstalled) + "]"));
    reply(framed("[" + release(kInstalled) + "]"));
    expect_failed(run_check());
    EXPECT_EQ(calls.size(), 6u);

    std::string items = "[" + release(kInstalled);
    for (int i = 0; i < 25; ++i)
        items += ",{\"tag_name\":\"other-" + std::to_string(i) + "\"}";
    reply(framed(items + "]"));
    expect_failed(run_check());
    EXPECT_EQ(calls.size(), 7u);
}

TEST_F(ForegroundRelease, EnforcesWireBudgetDuringChunkedReadsAndOnOversizedHeaders)
{
    std::string raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const auto chunk = "400\r\n" + std::string(1024, ' ') + "\r\n";
    for (int i = 0; i < 600; ++i)
        raw += chunk;
    raw += "2\r\n[]\r\n0\r\n\r\n";
    reply(raw);
    expect_failed(run_check());
    ASSERT_EQ(calls.size(), 1u);
    EXPECT_GT(calls[0].received, 8192u);
    EXPECT_LE(calls[0].received, 512u * 1024u);
    EXPECT_LT(calls[0].received, raw.size());

    reply("HTTP/1.1 200 OK\r\nX-Huge: " + std::string(32 * 1024, 'a') +
          "\r\nContent-Length: 2\r\n\r\n[]");
    expect_failed(run_check());
    EXPECT_LT(calls.back().received, 32u * 1024u);
}

TEST_F(ForegroundRelease, OneManualCheckAtATimeWithCooldownAcrossRepeatedConfiguration)
{
    reply(framed("[" + release(kInstalled) + "]"));
    reply(framed("[]"));
    set_pause(true);
    ReleaseCheckFixture check;
    check.configure(kVersion, manifest());
    ASSERT_TRUE(check.request());
    ASSERT_TRUE(at_read());
    EXPECT_EQ(check.status().phase, CheckPhase::checking);
    EXPECT_FALSE(check.request());
    check.configure(kVersion, manifest());
    EXPECT_EQ(check.status().phase, CheckPhase::checking);
    set_pause(false);
    EXPECT_EQ(finished(check).phase, CheckPhase::current);
    check.configure(kVersion, manifest());
    EXPECT_FALSE(check.request());
    EXPECT_EQ(check.status().phase, CheckPhase::current);
    EXPECT_EQ(calls.size(), 2u);
    reply("HTTP/1.1 503 Service Unavailable\r\n\r\n");
    check.expire_cooldown();
    EXPECT_TRUE(check.request());
    expect_failed(finished(check));
    EXPECT_EQ(calls.size(), 3u);
}

TEST_F(ForegroundRelease, ReconfigurationCancelsAnInFlightResultAndTeardownJoinsTheWorker)
{
    reply(framed("[" + release(kNext) + "]"));
    set_pause(true);
    {
        ReleaseCheckFixture check;
        check.configure(kVersion, manifest());
        ASSERT_TRUE(check.request());
        ASSERT_TRUE(at_read());
        check.configure(kVersion, "{}");
        expect_failed(check.status());
        EXPECT_FALSE(check.request());
        set_pause(false);
    }
    EXPECT_EQ(calls.size(), 1u);
}
} // namespace
