// ps5-discord - Active PS5/PS4 game detector and Discord Rich Presence.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
//
// Ported from ps5-discord-ng/src/presence.c and stream/stream_gw.cpp (MIT,
// Copyright (c) 2026 geodox). The process scan is deliberately offset-free:
// it reads the PID at +72 of each KERN_PROC_PROC entry and looks for a title
// ID inside the raw sceKernelGetAppInfo() buffer, so it does not depend on a
// firmware's struct packing.
#include "dc/presence.hpp"

#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "dc/net/http.hpp"
#include "dc/net/utc_clock.hpp"
#include "third_party/yyjson/yyjson.h"

extern "C" int sceKernelGetAppInfo(pid_t pid, void *info);

namespace dc::presence
{
namespace
{

// Rich Presence with a game icon needs a Discord application and a public
// host that serves <icon_base>/icon/<TITLE_ID>.png. These are ps5-discord-ng's
// public application and icon worker (the same values that project ships), so
// icons work out of the box; replace both with your own to stop sharing them.
constexpr const char *kApplicationId = "1578099828519469197";
constexpr const char *kIconBase = "https://ps5-discord-ng-icons.mcdoogledude.workers.dev";

constexpr const char *kUserAgent = "PSCord";

std::mutex g_icon_lock;
std::map<std::string, std::string> g_icon_cache; // tid -> "mp:..." ("" = pending/none)
std::atomic<bool> g_icon_updated{false};

std::string json_escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    return out;
}

// Retail title IDs only: four letters + five digits (PPSA01474, CUSA11826).
bool is_title_id(const std::string &tid)
{
    if (tid.size() != 9)
    {
        return false;
    }
    for (size_t i = 0; i < 9; ++i)
    {
        const unsigned char c = static_cast<unsigned char>(tid[i]);
        if (i < 4 ? !std::isupper(c) : !std::isdigit(c))
        {
            return false;
        }
    }
    return true;
}

int json_extract_str_after(const char *p, const char *key, char *out, size_t cap)
{
    char pat[64];
    std::snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *k = std::strstr(p, pat);
    if (k == nullptr)
    {
        return -1;
    }
    k = std::strchr(k + std::strlen(pat), ':');
    if (k == nullptr)
    {
        return -1;
    }
    ++k;
    while (*k == ' ' || *k == '\t' || *k == '\r' || *k == '\n')
    {
        ++k;
    }
    if (*k != '"')
    {
        return -1;
    }
    ++k;
    size_t i = 0;
    while (*k != '\0' && *k != '"' && i + 1 < cap)
    {
        if (*k == '\\' && k[1] != '\0')
        {
            ++k;
            out[i++] = (*k == 'n' || *k == 'r' || *k == 't') ? ' ' : *k;
        }
        else
        {
            out[i++] = *k;
        }
        ++k;
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

int read_title_from_param_json(const char *path, char *out, size_t cap)
{
    std::FILE *f = std::fopen(path, "rb");
    if (f == nullptr)
    {
        return -1;
    }
    std::vector<char> buf(65536);
    const size_t n = std::fread(buf.data(), 1, buf.size() - 1, f);
    std::fclose(f);
    buf[n] = '\0';

    int rc = -1;
    const char *en = std::strstr(buf.data(), "\"en-US\"");
    if (en != nullptr)
    {
        rc = json_extract_str_after(en, "titleName", out, cap);
    }
    if (rc != 0)
    {
        rc = json_extract_str_after(buf.data(), "titleName", out, cap);
    }
    return rc;
}

std::uint16_t rd16(const std::uint8_t *p)
{
    std::uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}

std::uint32_t rd32(const std::uint8_t *p)
{
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

int read_title_from_param_sfo(const char *path, char *out, size_t cap)
{
    std::FILE *f = std::fopen(path, "rb");
    if (f == nullptr)
    {
        return -1;
    }
    std::vector<std::uint8_t> buf(16384);
    const size_t n = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (n < 20 || std::memcmp(buf.data(), "\0PSF", 4) != 0)
    {
        return -1;
    }

    const std::uint32_t key_off = rd32(buf.data() + 0x08);
    const std::uint32_t data_off = rd32(buf.data() + 0x0c);
    const std::uint32_t count = rd32(buf.data() + 0x10);
    int rc = -1;
    for (std::uint32_t i = 0; i < count && 20 + (i + 1) * 16 <= n; ++i)
    {
        const std::uint8_t *e = buf.data() + 20 + i * 16;
        const std::uint16_t k_rel = rd16(e + 0);
        std::uint32_t d_len = rd32(e + 4);
        const std::uint32_t d_rel = rd32(e + 12);
        if (key_off + k_rel >= n || data_off + d_rel >= n)
        {
            continue;
        }
        if (std::strcmp(reinterpret_cast<const char *>(buf.data() + key_off + k_rel), "TITLE") != 0)
        {
            continue;
        }
        if (data_off + d_rel + d_len > n)
        {
            d_len = static_cast<std::uint32_t>(n - (data_off + d_rel));
        }
        if (d_len >= cap)
        {
            d_len = static_cast<std::uint32_t>(cap - 1);
        }
        std::memcpy(out, buf.data() + data_off + d_rel, d_len);
        out[d_len] = '\0';
        while (d_len > 0 &&
               (out[d_len - 1] == '\0' || out[d_len - 1] == '\n' || out[d_len - 1] == '\r'))
        {
            out[--d_len] = '\0';
        }
        if (d_len > 0)
        {
            rc = 0;
        }
        break;
    }
    return rc;
}

void lookup_game_name(const std::string &tid, char *name_out, size_t cap)
{
    char path[256];
    std::snprintf(path, sizeof(path), "/system_data/priv/appmeta/%s/param.json", tid.c_str());
    if (read_title_from_param_json(path, name_out, cap) == 0)
    {
        return;
    }
    std::snprintf(path, sizeof(path), "/user/appmeta/%s/param.json", tid.c_str());
    if (read_title_from_param_json(path, name_out, cap) == 0)
    {
        return;
    }
    std::snprintf(path, sizeof(path), "/system_data/priv/appmeta/%s/param.sfo", tid.c_str());
    if (read_title_from_param_sfo(path, name_out, cap) == 0)
    {
        return;
    }
    std::snprintf(path, sizeof(path), "/user/appmeta/%s/param.sfo", tid.c_str());
    if (read_title_from_param_sfo(path, name_out, cap) == 0)
    {
        return;
    }
    std::snprintf(name_out, cap, "%s", tid.c_str());
}

bool is_game_tid_at(const std::uint8_t *p)
{
    if (std::memcmp(p, "PPSA", 4) != 0 && std::memcmp(p, "CUSA", 4) != 0 &&
        std::memcmp(p, "PPXA", 4) != 0 && std::memcmp(p, "CUSB", 4) != 0)
    {
        return false;
    }
    for (int i = 4; i < 9; ++i)
    {
        if (!std::isdigit(p[i]))
        {
            return false;
        }
    }
    return p[9] == '\0';
}

// The title ID of a process, or "" when it is not an application.
std::string app_title_id(pid_t pid)
{
    std::uint8_t raw[0x80];
    std::memset(raw, 0, sizeof(raw));
    if (sceKernelGetAppInfo(pid, raw) != 0)
    {
        return {};
    }
    for (size_t k = 0; k + 10 <= 0x60; ++k)
    {
        if (is_game_tid_at(raw + k))
        {
            return std::string(reinterpret_cast<const char *>(raw + k), 9);
        }
    }
    return {};
}

// Walks KERN_PROC_PROC once and gives each application process to visit.
// visit(pid, title) returns true to stop the scan.
template <typename Visit> bool scan_titles(Visit visit)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0) < 0 || size == 0)
    {
        return false;
    }
    std::vector<std::uint8_t> buf(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0) < 0)
    {
        return false;
    }

    size_t off = 0;
    while (off + 80 <= size)
    {
        std::int32_t struct_size = 0;
        std::int32_t pid = 0;
        std::memcpy(&struct_size, buf.data() + off, 4);
        std::memcpy(&pid, buf.data() + off + 72, 4); // KP_PID_OFF
        if (struct_size <= 0 || off + static_cast<size_t>(struct_size) > size)
        {
            break;
        }
        if (pid > 1)
        {
            const std::string tid = app_title_id(static_cast<pid_t>(pid));
            if (!tid.empty() && visit(static_cast<pid_t>(pid), tid))
            {
                return true;
            }
        }
        off += static_cast<size_t>(struct_size);
    }
    return false;
}

std::string normalize_icon_base()
{
    std::string base = kIconBase;
    while (!base.empty() && base.back() == '/')
    {
        base.pop_back();
    }
    return base;
}

void register_icon(std::string tid, std::string token)
{
    const std::string base = normalize_icon_base();
    if (base.empty() || kApplicationId[0] == '\0')
    {
        return;
    }
    const std::string url = base + "/icon/" + tid + ".png";
    const std::string path = std::string("https://discord.com/api/v9/applications/") +
                             kApplicationId + "/external-assets";
    net::Headers headers = {
        {"User-Agent", kUserAgent},
        {"Content-Type", "application/json"},
        {"Authorization", token},
        {"Origin", "https://discord.com"},
        {"Referer", "https://discord.com/channels/@me"},
    };
    const std::string body = "{\"urls\":[\"" + json_escape(url) + "\"]}";
    const net::Response response = net::request("POST", path, headers, body);

    std::string asset;
    if (response.status == 200)
    {
        yyjson_doc *doc = yyjson_read(response.body.data(), response.body.size(), 0);
        yyjson_val *root = doc != nullptr ? yyjson_doc_get_root(doc) : nullptr;
        yyjson_val *first = yyjson_is_arr(root) ? yyjson_arr_get_first(root) : nullptr;
        const char *external = yyjson_is_obj(first)
                                   ? yyjson_get_str(yyjson_obj_get(first, "external_asset_path"))
                                   : nullptr;
        if (external != nullptr && external[0] != '\0')
        {
            asset = std::string("mp:") + external;
        }
        if (doc != nullptr)
        {
            yyjson_doc_free(doc);
        }
    }
    if (asset.empty())
    {
        std::printf("[presence] external-assets failed for %s (HTTP %d)\n", tid.c_str(),
                    response.status);
        return;
    }

    {
        std::lock_guard<std::mutex> hold(g_icon_lock);
        g_icon_cache[tid] = asset;
    }
    g_icon_updated.store(true);
    std::printf("[presence] game icon ready for %s\n", tid.c_str());
}

} // namespace

bool detect(Game *game)
{
    if (game == nullptr)
    {
        return false;
    }
    game->title_id.clear();
    game->name.clear();

    const pid_t self = getpid();
    const std::string own_tid = app_title_id(self);

    Game found;
    const bool hit = scan_titles(
        [&](pid_t pid, const std::string &tid)
        {
            if (pid == self || tid == own_tid || tid == kAppTitleId)
            {
                return false;
            }
            char name[128] = {0};
            lookup_game_name(tid, name, sizeof(name));
            found.title_id = tid;
            found.name = name;
            return true;
        });
    if (hit)
    {
        *game = std::move(found);
    }
    return hit;
}

std::string icon_asset(const std::string &title_id, const std::string &user_token)
{
    if (kApplicationId[0] == '\0' || kIconBase[0] == '\0' || user_token.empty() ||
        !is_title_id(title_id))
    {
        return {};
    }

    std::string asset;
    bool start = false;
    {
        std::lock_guard<std::mutex> hold(g_icon_lock);
        const auto it = g_icon_cache.find(title_id);
        if (it != g_icon_cache.end())
        {
            asset = it->second;
        }
        else
        {
            g_icon_cache[title_id] = "";
            start = true;
        }
    }
    if (start)
    {
        std::thread(register_icon, title_id, user_token).detach();
    }
    return asset;
}

bool take_icon_update()
{
    return g_icon_updated.exchange(false);
}

std::int64_t now_ms()
{
    // Discord's clock, not the console's: a drifted PS5 clock makes the start
    // timestamp land in the future and Discord then shows 0:00 forever.
    return net::utc_now_ms();
}

std::string update_payload(const Game &game, std::int64_t started_ms, const std::string &icon)
{
    std::string activities = "[]";
    if (game.valid() && !game.name.empty())
    {
        std::string activity = "{\"name\":\"" + json_escape(game.name) +
                               "\",\"type\":0,\"details\":\"Playing on PlayStation 5\","
                               "\"timestamps\":{\"start\":" +
                               std::to_string(started_ms) + "}";
        if (!icon.empty() && kApplicationId[0] != '\0')
        {
            activity += std::string(",\"application_id\":\"") + kApplicationId +
                        "\",\"assets\":{\"large_image\":\"" + json_escape(icon) +
                        "\",\"large_text\":\"" + json_escape(game.name) + "\"}";
        }
        activity += "}";
        activities = "[" + activity + "]";
    }
    return "{\"op\":3,\"d\":{\"since\":0,\"activities\":" + activities +
           ",\"status\":\"online\",\"afk\":false}}";
}

} // namespace dc::presence
