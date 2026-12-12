// ps5-discord - Unit tests for Discord voice, direct-call, and daemon IPC helpers.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "dc/voice_protocol.hpp"

#include <gtest/gtest.h>

namespace
{

TEST(VoiceProtocol, FormatsOp4ForGuildAndDmCalls)
{
    EXPECT_EQ(dc::voice_state_op4_json("111", "222", false, false),
              "{\"op\":4,\"d\":{\"guild_id\":\"111\",\"channel_id\":\"222\","
              "\"self_mute\":false,\"self_deaf\":false}}");
    EXPECT_EQ(dc::voice_state_op4_json("111", "", false, true),
              "{\"op\":4,\"d\":{\"guild_id\":\"111\",\"channel_id\":null,"
              "\"self_mute\":false,\"self_deaf\":true}}");
    EXPECT_EQ(dc::voice_state_op4_json("", "333", true, false),
              "{\"op\":4,\"d\":{\"guild_id\":null,\"channel_id\":\"333\","
              "\"self_mute\":true,\"self_deaf\":false}}");
    EXPECT_EQ(dc::voice_state_op4_json("", "", false, false),
              "{\"op\":4,\"d\":{\"guild_id\":null,\"channel_id\":null,"
              "\"self_mute\":false,\"self_deaf\":false}}");
}

TEST(VoiceProtocol, MatchesVoiceServerUpdatesForGuildAndDm)
{
    EXPECT_TRUE(dc::voice_server_matches("111", "222", "111", ""));
    EXPECT_TRUE(dc::voice_server_matches("111", "222", "111", "222"));
    EXPECT_FALSE(dc::voice_server_matches("111", "222", "999", "222"));
    EXPECT_FALSE(dc::voice_server_matches("111", "222", "", "222"));

    EXPECT_TRUE(dc::voice_server_matches("", "333", "", "333"));
    EXPECT_FALSE(dc::voice_server_matches("", "333", "", "444"));
    EXPECT_FALSE(dc::voice_server_matches("", "333", "111", "333"));
    EXPECT_FALSE(dc::voice_server_matches("", "", "", ""));
}

TEST(VoiceProtocol, SelectsVoiceIdentifyServerId)
{
    EXPECT_EQ(dc::voice_identify_server_id("111", "222"), "111");
    EXPECT_EQ(dc::voice_identify_server_id("", "333"), "333");
}

TEST(VoiceProtocol, RoundTripsLoopbackGuildEncoding)
{
    EXPECT_EQ(dc::bg_encode_guild("111"), "111");
    EXPECT_EQ(dc::bg_decode_guild("111"), "111");
    EXPECT_EQ(dc::bg_encode_guild(""), "-");
    EXPECT_EQ(dc::bg_decode_guild("-"), "");
    EXPECT_EQ(dc::bg_decode_guild(""), "");
}

TEST(VoiceProtocol, SelectsStreamCreateType)
{
    EXPECT_STREQ(dc::stream_create_type("111"), "guild");
    EXPECT_STREQ(dc::stream_create_type(""), "call");
}

} // namespace
