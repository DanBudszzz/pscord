// PSCord - Verify opt-in presence against independent gateway session fixtures.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "dc/foreground_activity.hpp"
#include "third_party/yyjson/yyjson.h"

#include <gtest/gtest.h>
#include <memory>

namespace
{
using Doc = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
Doc parse(const std::string &text)
{
    return {yyjson_read(text.data(), text.size(), 0), yyjson_doc_free};
}
auto root(const Doc &doc)
{
    return yyjson_doc_get_root(doc.get());
}

TEST(ForegroundActivity, RequiresOptInAndItsOwnVisibleSession)
{
    dc::ForegroundActivity app;
    auto ready = parse(
        R"({"session_id":"this","sessions":[{"session_id":"other","status":"online","activities":[]}]})");
    app.ready(root(ready));
    EXPECT_TRUE(app.change(true).frame.empty());
    auto session = parse(R"([{"session_id":"this","status":"online","activities":[]}])");
    app.sessions(root(session));
    EXPECT_TRUE(app.change(false).frame.empty());
    EXPECT_TRUE(
        app.change(true).frame.empty()); // A session alone doesn't establish account visibility.
    EXPECT_EQ(app.feedback(true), dc::ActivityFeedback::waiting);
    auto allow = parse(R"({"show_current_game":true})");
    app.privacy(root(allow));
    const auto send = app.change(true);
    ASSERT_FALSE(send.frame.empty());
    auto frame = parse(send.frame);
    ASSERT_TRUE(frame);
    EXPECT_EQ(yyjson_get_int(yyjson_obj_get(root(frame), "op")), 3);
    auto *arr = yyjson_obj_get(yyjson_obj_get(root(frame), "d"), "activities");
    ASSERT_EQ(yyjson_arr_size(arr), 1u);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(arr, 0), "name")), "PSCord");
    EXPECT_EQ(app.feedback(true), dc::ActivityFeedback::pending); // not delivered yet
    app.delivered(send);
    EXPECT_EQ(app.feedback(true), dc::ActivityFeedback::submitted);
    EXPECT_TRUE(app.change(true).frame.empty());
    auto stop = app.change(false);
    ASSERT_FALSE(stop.frame.empty());
    auto cleared = parse(stop.frame);
    EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(yyjson_obj_get(root(cleared), "d"), "activities")),
              0u);
    app.delivered(stop);
    EXPECT_TRUE(app.change(false).frame.empty());
}

TEST(ForegroundActivity, PreservesStatusAndWithdrawsOnlyItsOwnEntry)
{
    dc::ForegroundActivity app;
    auto ready = parse(R"({"session_id":"this","user_settings":{"show_current_game":true}})");
    app.ready(root(ready));
    auto sessions = parse(
        R"([{"session_id":"another","status":"online","activities":[{"name":"other-device-game","type":0}]},{"session_id":"this","status":"dnd","afk":true,"since":123,"activities":[{"name":"Custom Status","type":4,"state":"Busy"}]}])");
    app.sessions(root(sessions));
    auto add = app.change(true);
    ASSERT_TRUE(add.sharing);
    EXPECT_EQ(add.frame.find("other-device-game"), std::string::npos);
    app.delivered(add);
    auto echo = parse(
        R"([{"session_id":"this","status":"dnd","afk":true,"since":123,"activities":[{"name":"Custom Status","type":4,"state":"Busy"},{"type":0,"name":"PSCord"}]}])");
    app.sessions(root(echo));
    const auto remove = app.change(false);
    auto result = parse(remove.frame);
    ASSERT_TRUE(result);
    auto *d = yyjson_obj_get(root(result), "d"), *arr = yyjson_obj_get(d, "activities");
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(d, "status")), "dnd");
    EXPECT_TRUE(yyjson_get_bool(yyjson_obj_get(d, "afk")));
    EXPECT_EQ(yyjson_get_uint(yyjson_obj_get(d, "since")), 123u);
    ASSERT_EQ(yyjson_arr_size(arr), 1u);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(yyjson_arr_get(arr, 0), "state")), "Busy");
}

TEST(ForegroundActivity, InvisiblePrivacyAndHiddenEntriesCannotBePublished)
{
    dc::ForegroundActivity app;
    auto ready = parse(
        R"({"session_id":"this","user_settings":{"show_current_game":false},"sessions":[{"session_id":"this","status":"online","activities":[]}]})");
    app.ready(root(ready));
    EXPECT_TRUE(app.change(true).frame.empty());
    auto settings = parse(R"({"show_current_game":true})");
    app.privacy(root(settings));
    app.delivered(app.change(true));
    auto invisible = parse(
        R"([{"session_id":"this","status":"invisible","activities":[],"hidden_activities":[{"name":"private title","type":0}]}])");
    app.sessions(root(invisible));
    auto change = app.change(true);
    ASSERT_FALSE(change.frame.empty());
    EXPECT_FALSE(change.sharing);
    EXPECT_EQ(change.frame.find("private title"), std::string::npos);
    EXPECT_NE(change.frame.find("invisible"), std::string::npos);
    app.delivered(change);
    EXPECT_TRUE(app.change(true).frame.empty());
}

TEST(ForegroundActivity, ReconnectDoesNotTakeOverAnExistingActivityOrEchoSecrets)
{
    dc::ForegroundActivity app;
    auto ready = parse(
        R"({"session_id":"this","user_settings":{"show_current_game":true},"sessions":[{"session_id":"this","status":"online","activities":[]}]})");
    app.ready(root(ready));
    app.delivered(app.change(true));
    auto fresh = parse(
        R"({"session_id":"next","user_settings":{"show_current_game":true},"sessions":[{"session_id":"next","status":"online","activities":[{"type":0,"name":"PSCord"}]}]})");
    app.ready(root(fresh));
    EXPECT_TRUE(app.change(true).frame.empty());
    EXPECT_TRUE(app.change(false).frame.empty());
    auto unsafe = parse(
        R"([{"session_id":"next","status":"online","activities":[{"name":"session activity","type":0,"secrets":{"join":"sample"}}]}])");
    app.sessions(root(unsafe));
    EXPECT_TRUE(app.change(true).frame.empty());
}
} // namespace
