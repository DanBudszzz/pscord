// PSCord - Verify delivery counts and persisted Go Live attempts without a console.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "stream/stream_diagnostics.hpp"
#include "dc/stream_route.hpp"
#include "stream/rtp_packetizer.hpp"
#include "third_party/yyjson/yyjson.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <gtest/gtest.h>

namespace
{
using namespace dc::stream;
using namespace dc::stream::diag;

TEST(GoLiveRoute, AnnouncementAndServerMayArriveInEitherOrderButMustMatchThePublisher)
{
    dc::presence::StreamRoute r;
    r.request("10", "20", "30");
    EXPECT_FALSE(r.assign("guild:10:20:31", "elsewhere", "other"));
    EXPECT_TRUE(r.assign("guild:10:20:30", "first", "first-token"));
    EXPECT_FALSE(r.ready());
    EXPECT_FALSE(r.announce("guild:10:21:30", "second", "rtc"));
    EXPECT_TRUE(r.announce("guild:10:20:30", "123", "20"));
    EXPECT_TRUE(r.ready());
    EXPECT_FALSE(r.matches("guild:10:20:31"));
    r.request("10", "20", "30");
    EXPECT_TRUE(r.token.empty());
    EXPECT_TRUE(r.endpoint.empty());
    EXPECT_FALSE(r.ready());
    EXPECT_TRUE(r.announce("guild:10:20:30", "124", "20"));
    EXPECT_FALSE(r.ready());
    EXPECT_TRUE(r.assign("guild:10:20:30", "second", "second-token"));
    EXPECT_TRUE(r.ready());
}

TEST(GoLiveRoute, MissingFieldsDoNotStartMediaAndCancelledRequestsIgnoreLateEvents)
{
    dc::presence::StreamRoute r;
    r.request("10", "20", "30");
    EXPECT_TRUE(r.announce(r.expected, "", "20"));
    EXPECT_TRUE(r.assign(r.expected, "first", "token"));
    EXPECT_FALSE(r.ready());
    r.request("10", "21", "30");
    EXPECT_FALSE(r.assign("guild:10:20:30", "late", "token"));
    r = {};
    EXPECT_FALSE(r.matches(""));
    EXPECT_FALSE(r.announce("guild:10:21:30", "123", "21"));
}

TEST(StreamMeter, InspectsOnlyAnnexBHeadersAndDistinguishesEncoderHint)
{
    const std::uint8_t au[] = {0, 0, 1, 0x67, 16, 0, 0, 0, 1, 0x68, 16, 0, 0, 1, 0x65, 19};
    const NalInfo nal = inspect_annex_b(au, sizeof au);
    EXPECT_TRUE(nal.annex_b && nal.sps && nal.pps && nal.idr);
    EXPECT_FALSE(inspect_annex_b(au, 3).annex_b);
    EXPECT_FALSE(inspect_annex_b(au + 14, 1).idr);
    Meter meter;
    meter.video_input(nal, false);
    EXPECT_EQ(meter.read().get(Count::idr), 1u);
    EXPECT_EQ(meter.read().get(Count::encoder_keyframes), 0u);
}

TEST(StreamMeter, AStartupUnitCanContainADependentPictureAfterItsHeaders)
{
    const std::uint8_t au[] = {0, 0, 1, 0x67, 16, 0, 0, 1, 0x68, 16,
                               0, 0, 1, 0x65, 19, 0, 0, 1, 0x61, 20};
    const auto nal = inspect_annex_b(au, sizeof au);
    EXPECT_TRUE(nal.sps && nal.pps && nal.idr && nal.dependent);
    EXPECT_FALSE(inspect_annex_b(au, sizeof au - 5).dependent);
}

TEST(StreamMeter, PartialFragmentedIdrIsNotASentFrame)
{
    std::vector<std::uint8_t> frame(kMaxRtpPayload * 3, 9);
    frame[0] = frame[1] = 0;
    frame[2] = 1;
    frame[3] = 0x65;
    const auto info = inspect_annex_b(frame.data(), frame.size());
    Meter meter;
    std::uint16_t sequence = 7;
    for (int pass = 0; pass < 3; ++pass)
    {
        Delivery delivery;
        meter.video_input(info, true);
        const auto count = packetize_h264(
            frame.data(), frame.size(), 100, 1, &sequence,
            [&](const std::uint8_t *h, std::size_t hl, const std::uint8_t *, std::size_t pl)
            {
                const auto bytes = hl + pl + 20;
                if (pass == 0 && delivery.packets == 1)
                    return delivery.udp_result(-1, bytes, false, EAGAIN);
                if (pass == 1)
                {
                    ++delivery.seal_fail;
                    return false;
                }
                return delivery.udp_result(static_cast<std::ptrdiff_t>(bytes), bytes,
                                           (h[1] & 0x80) != 0, 0);
            });
        EXPECT_EQ(count, delivery.packets);
        meter.output(true, delivery, info);
        if (pass < 2)
            EXPECT_EQ(meter.read().get(Count::video_complete), 0u);
    }
    const auto t = meter.read();
    EXPECT_EQ(t.get(Count::video_inputs), 3u);
    EXPECT_EQ(t.get(Count::video_partial), 1u);
    EXPECT_EQ(t.get(Count::video_zero), 1u);
    EXPECT_EQ(t.get(Count::video_complete), 1u);
    EXPECT_EQ(t.get(Count::video_idr_complete), 1u);
    EXPECT_EQ(t.get(Count::video_seal_fail), 1u);
    EXPECT_EQ(t.get(Count::video_send_fail), 1u);
    EXPECT_EQ(t.last_udp_errno, EAGAIN);
}

TEST(StreamMeter, ShortDatagramIsNotAcceptedAndOpusNeedsNoVideoMarker)
{
    Meter meter;
    Delivery audio;
    EXPECT_FALSE(audio.udp_result(7, 16, true, 0));
    EXPECT_TRUE(audio.udp_result(16, 16, false, 0));
    meter.output(false, audio);
    const auto t = meter.read();
    EXPECT_EQ(t.get(Count::audio_packets), 1u);
    EXPECT_EQ(t.get(Count::audio_bytes), 16u);
    EXPECT_EQ(t.get(Count::audio_send_fail), 1u);
    EXPECT_EQ(t.get(Count::video_complete), 0u);
}

using Document = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
class StreamJournal : public testing::Test
{
  protected:
    std::string dir;
    static inline std::uint64_t time = 1000;
    static std::uint64_t clock()
    {
        return time;
    }
    void SetUp() override
    {
        const char *tmp = std::getenv("TMPDIR");
        dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/pscord-trace-XXXXXX";
        ASSERT_NE(::mkdtemp(dir.data()), nullptr);
        time = 1000;
    }
    void TearDown() override
    {
        for (const char *f : {"go-live-latest.json", "go-live-previous.json", "blocked"})
            ::unlink((dir + "/" + f).c_str());
        ::rmdir(dir.c_str());
    }
    Document load(const char *filename = "go-live-latest.json") const
    {
        std::ifstream f(dir + "/" + filename);
        std::string bytes((std::istreambuf_iterator<char>(f)), {});
        return {yyjson_read(bytes.data(), bytes.size(), 0), yyjson_doc_free};
    }
};

TEST_F(StreamJournal, RejectionWithoutMediaSurvivesRotationAndLateEventsCannotCrossAttempts)
{
    Journal j(dir, clock);
    const auto first = j.begin(Options{}, true, true);
    j.mark(first, Stage::create_requested);
    time += 8000;
    j.mark(first, Stage::rejected, 1);
    j.end(first, Stage::gave_up);
    const auto second = j.begin(Options{}, false, false);
    j.mark(first, Stage::capture_open);
    j.sample(first, {}, Phase::live, 1, true);
    j.end(first, Stage::stopped);
    auto prev = load("go-live-previous.json"), cur = load();
    ASSERT_TRUE(prev && cur);
    auto *p = yyjson_doc_get_root(prev.get());
    auto *c = yyjson_doc_get_root(cur.get());
    EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(p, "intent_ended")));
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(c, "attempt")), second);
    EXPECT_EQ(yyjson_obj_size(yyjson_obj_get(c, "milestones")), 0u);
    EXPECT_EQ(yyjson_get_int(yyjson_obj_get(
                  yyjson_obj_get(yyjson_obj_get(p, "milestones"), "stream_deleted"), "value")),
              1);
    struct stat st
    {
    };
    ASSERT_EQ(::stat((dir + "/go-live-latest.json").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 077, 0u);
}

TEST_F(StreamJournal, RecentHistoryIsBoundedAndKeepsFinalCountersAndActualWorkerSettings)
{
    Journal j(dir, clock);
    Options opt;
    const auto id = j.begin(opt, true, true);
    opt.fps = 60;
    j.media_begin(id, opt);
    j.mark(id, Stage::capture_open, 1);
    Meter meter;
    for (int i = 0; i < 65; ++i)
    {
        time += 5000;
        meter.video_input({}, false);
        j.sample(id, meter.read(), Phase::live, 0);
    }
    j.end(id, Stage::stopped);
    meter.add(Count::audio_inputs);
    j.mark(id, Stage::media_end);
    j.sample(id, meter.read(), Phase::live, 0, true);
    auto doc = load();
    ASSERT_TRUE(doc);
    auto *r = yyjson_doc_get_root(doc.get());
    EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(r, "recent")), 12u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(r, "totals"), "video_inputs")), 65u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(r, "totals"), "audio_inputs")), 1u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(r, "media_options"), "fps")), 60u);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(r, "viewer_playback")), "unverified");
    j.media_begin(id, opt);
    auto next = load();
    ASSERT_TRUE(next);
    auto *n = yyjson_doc_get_root(next.get());
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(n, "media_run")), 1u);
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(n, "totals"), "video_inputs")), 65u);
}

TEST_F(StreamJournal, UnavailableStorageNeverStopsTheSender)
{
    const std::string file = dir + "/blocked";
    std::ofstream(file) << "keep";
    Journal j(file, clock);
    const auto id = j.begin({}, true, false);
    j.media_begin(id, {});
    j.sample(id, {}, Phase::failed, 0, true);
    j.end(id, Stage::stopped);
    std::ifstream f(file);
    std::string text;
    f >> text;
    EXPECT_EQ(text, "keep");
}
} // namespace
