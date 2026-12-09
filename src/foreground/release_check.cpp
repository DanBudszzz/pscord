// PSCord - Check the public foreground release feed without downloading an update.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "foreground/release_check.hpp"

#include <algorithm>
#include <memory>
#include <set>
#include <string_view>

#include "dc/net/http.hpp"
#include "third_party/yyjson/yyjson.h"

namespace dc::foreground
{
namespace
{

constexpr char kFeed[] = "https://api.github.com/repos/DanBudszzz/pscord/releases";
constexpr char kReleases[] = "https://github.com/DanBudszzz/pscord/releases/";
constexpr char kZip[] = "PPSA99190.zip";
constexpr char kChecksum[] = "SHA256SUMS";
constexpr std::string_view kSuffix = "-foreground.";
constexpr size_t kVersionSize = 10; // NN.NNN.NNN
constexpr size_t kMaxTag = 255;
constexpr size_t kPerPage = 25;
constexpr int kMaxPages = 4;
constexpr size_t kWireBudget = 512 * 1024; // Per page, including HTTP framing.
constexpr auto kCooldown = std::chrono::minutes(5);

auto parse(const std::string &json)
{
    return std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>(
        yyjson_read(json.data(), json.size(), 0), yyjson_doc_free);
}

// Reject ambiguous identity fields. Escaped NUL bytes are data, not string terminators.
yyjson_val *field(yyjson_val *object, const char *name)
{
    yyjson_val *found = nullptr;
    auto iter = yyjson_obj_iter_with(object);
    while (auto *key = yyjson_obj_iter_next(&iter))
    {
        if (yyjson_equals_str(key, name))
        {
            if (found)
                return nullptr;
            found = yyjson_obj_iter_get_val(key);
        }
    }
    return found;
}

std::string_view text(yyjson_val *object, const char *name)
{
    auto *value = field(object, name);
    return yyjson_is_str(value) ? std::string_view(yyjson_get_str(value), yyjson_get_len(value))
                                : std::string_view{};
}

bool digit(char c)
{
    return c >= '0' && c <= '9';
}

bool foreground_tag(std::string_view tag)
{
    if (tag.size() <= kVersionSize + kSuffix.size() || tag.size() > kMaxTag ||
        tag.substr(kVersionSize, kSuffix.size()) != kSuffix)
        return false;
    for (size_t i = 0; i < kVersionSize; ++i)
    {
        if ((i == 2 || i == 6) ? tag[i] != '.' : !digit(tag[i]))
            return false;
    }
    const auto iteration = tag.substr(kVersionSize + kSuffix.size());
    return iteration.front() != '0' && std::all_of(iteration.begin(), iteration.end(), digit);
}

// The base version is fixed-width. Comparing digit counts first orders the canonical positive
// decimal iterations numerically, including 9 -> 10, without any integer overflow.
bool newer(std::string_view a, std::string_view b)
{
    const int base = a.substr(0, kVersionSize).compare(b.substr(0, kVersionSize));
    if (base != 0)
        return base > 0;
    if (a.size() != b.size())
        return a.size() > b.size();
    return a > b;
}

std::string installed_tag(const std::string &version, const std::string &manifest)
{
    if (version.size() != kVersionSize || manifest.size() > 16 * 1024)
        return {};
    auto doc = parse(manifest);
    auto *root = yyjson_doc_get_root(doc.get());
    const auto tag = text(root, "releaseTag");
    if (text(root, "edition") != "foreground" || text(root, "channel") != "prerelease" ||
        text(root, "contentVersion") != version || !foreground_tag(tag) ||
        tag.substr(0, kVersionSize) != version)
        return {};
    return std::string(tag);
}

bool has_assets(yyjson_val *release, const std::string &tag)
{
    auto *assets = field(release, "assets");
    const auto prefix = std::string(kReleases) + "download/" + tag + "/";
    bool zip = false, checksum = false;
    yyjson_val *asset = nullptr;
    size_t i, count;
    yyjson_arr_foreach(assets, i, count, asset)
    {
        const auto name = text(asset, "name");
        if (name.empty())
            return false;
        if (name != kZip && name != kChecksum)
            continue;
        bool &seen = name == kZip ? zip : checksum;
        const auto *size = field(asset, "size");
        if (seen || text(asset, "state") != "uploaded" || !yyjson_is_uint(size) ||
            yyjson_get_uint(size) == 0 ||
            text(asset, "browser_download_url") != prefix + (name == kZip ? kZip : kChecksum))
            return false;
        seen = true;
    }
    return zip && checksum;
}

CheckStatus failed(const char *reason)
{
    return {CheckPhase::failed, reason, {}};
}

struct Feed
{
    std::set<std::string> seen;
    std::string latest;
    bool ready = false;

    bool consider(yyjson_val *release)
    {
        const auto tag = text(release, "tag_name");
        // A repeated tag across pages can mean the list moved during the scan.
        if (tag.empty() || tag.size() > kMaxTag || !seen.emplace(tag).second)
            return false;
        if (!foreground_tag(tag))
            return true;
        const auto *draft = field(release, "draft");
        const auto *pre = field(release, "prerelease");
        if (!yyjson_is_bool(draft) || !yyjson_is_bool(pre))
            return false;
        if (yyjson_is_true(draft) || yyjson_is_false(pre))
            return true;
        if (latest.empty() || newer(tag, latest))
        {
            latest = tag;
            ready = !text(release, "published_at").empty() && has_assets(release, latest);
        }
        return true;
    }

    CheckStatus finish(const std::string &installed) const
    {
        if (latest.empty())
            return failed("No published foreground prerelease was found.");
        if (!ready)
            return failed("Could not verify the latest foreground release and its files.");
        if (!newer(latest, installed))
            return {CheckPhase::current, "No newer foreground release found.", {}};
        return {CheckPhase::newer, "New release: " + latest,
                std::string(kReleases) + "tag/" + latest};
    }
};

CheckStatus check_feed(const std::string &installed, const std::atomic<bool> &cancelled)
{
    const net::Headers headers{{"Accept", "application/vnd.github+json"},
                               {"User-Agent", "PSCord"},
                               {"X-GitHub-Api-Version", "2022-11-28"}};
    Feed feed;
    for (int page = 1; page <= kMaxPages; ++page)
    {
        if (cancelled.load())
            return failed("Release check cancelled.");
        const auto url = std::string(kFeed) + "?per_page=" + std::to_string(kPerPage) +
                         "&page=" + std::to_string(page);
        const auto reply = net::get_bounded(url, headers, kWireBudget, cancelled);
        if (reply.status == 403 || reply.status == 429)
            return failed("GitHub limited the release check. Try again later.");
        if (!reply.error.empty() || reply.status != 200)
            return failed("Could not read the complete GitHub release list. Try again later.");
        auto doc = parse(reply.body);
        auto *items = yyjson_doc_get_root(doc.get());
        if (!yyjson_is_arr(items) || yyjson_arr_size(items) > kPerPage)
            return failed("GitHub returned an invalid release list.");
        // An empty page confirms the end without ever following a URL supplied by the feed.
        if (yyjson_arr_size(items) == 0)
            return feed.finish(installed);
        yyjson_val *item = nullptr;
        size_t i, count;
        yyjson_arr_foreach(items, i, count, item)
        {
            if (!feed.consider(item))
                return failed("The GitHub release list is incomplete or changed during the check.");
        }
    }
    return failed("The GitHub release list exceeded the check limit.");
}

} // namespace

ReleaseCheck &ReleaseCheck::instance()
{
    static ReleaseCheck checker;
    return checker;
}

ReleaseCheck::~ReleaseCheck()
{
    {
        std::lock_guard hold(lock_);
        stopping_ = true;
        cancelled_.store(true);
    }
    wake_.notify_one();
    if (started_)
        pthread_join(worker_, nullptr);
}

void ReleaseCheck::configure(const std::string &installed_content_version,
                             const std::string &edition_manifest_json)
{
    auto tag = installed_tag(installed_content_version, edition_manifest_json);
    std::lock_guard hold(lock_);
    if (!tag.empty() && tag == installed_tag_)
        return;
    cancelled_.store(true);
    installed_tag_ = std::move(tag);
    status_ = installed_tag_.empty()
                  ? failed("Could not verify the installed foreground edition and release tag.")
                  : CheckStatus{CheckPhase::idle, "Ready to check for a foreground release.", {}};
}

bool ReleaseCheck::request()
{
    std::lock_guard hold(lock_);
    if (installed_tag_.empty())
    {
        status_ = failed("Could not verify the installed foreground edition and release tag.");
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (busy_ || stopping_ || now < next_request_)
        return false;
    next_request_ = now + kCooldown;
    if (!started_)
    {
        // pthread_create reports errors on the exception-free target. Match the voice worker's
        // TLS handshake stack and keep thread creation off the constructor path.
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0)
        {
            if (pthread_attr_setstacksize(&attr, 1 << 20) == 0)
                started_ = pthread_create(
                               &worker_, &attr,
                               [](void *self) -> void *
                               {
                                   static_cast<ReleaseCheck *>(self)->run();
                                   return nullptr;
                               },
                               this) == 0;
            pthread_attr_destroy(&attr);
        }
        if (!started_)
        {
            status_ = failed("Could not start the release check. Try again later.");
            return false;
        }
    }
    cancelled_.store(false);
    busy_ = true;
    status_ = {CheckPhase::checking, "Checking GitHub for foreground releases...", {}};
    wake_.notify_one();
    return true;
}

CheckStatus ReleaseCheck::status() const
{
    std::lock_guard hold(lock_);
    return status_;
}

void ReleaseCheck::run()
{
    std::unique_lock hold(lock_);
    for (;;)
    {
        wake_.wait(hold, [this] { return stopping_ || busy_; });
        if (stopping_)
            return;
        const auto installed = installed_tag_;
        hold.unlock();
        auto result = check_feed(installed, cancelled_);
        hold.lock();
        if (!cancelled_.load())
            status_ = std::move(result);
        busy_ = false;
    }
}

} // namespace dc::foreground
