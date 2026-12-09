// ps5-discord - Minimal HTTPS/1.1 client on TlsStream.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT
#include "dc/net/http.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <vector>
#include <strings.h>

#include "dc/net/tls.hpp"
#include "dc/net/utc_clock.hpp"

namespace dc::net
{
namespace
{

std::string decode_chunked(const std::string &raw)
{
    std::string out;
    size_t pos = 0;
    while (pos < raw.size())
    {
        size_t eol = raw.find("\r\n", pos);
        if (eol == std::string::npos)
        {
            break;
        }
        size_t len = std::strtoul(raw.c_str() + pos, nullptr, 16);
        pos = eol + 2;
        if (len == 0 || pos + len > raw.size())
        {
            break;
        }
        out.append(raw, pos, len);
        pos += len + 2;
    }
    return out;
}

} // namespace

bool split_url(const std::string &url, std::string &host, int &port, std::string &path)
{
    const std::string scheme = "https://";
    if (url.compare(0, scheme.size(), scheme) != 0)
    {
        return false;
    }
    size_t start = scheme.size();
    size_t slash = url.find('/', start);
    std::string authority =
        url.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
    path = slash == std::string::npos ? "/" : url.substr(slash);
    size_t colon = authority.find(':');
    port = 443;
    if (colon != std::string::npos)
    {
        port = std::atoi(authority.c_str() + colon + 1);
        authority.resize(colon);
    }
    host = authority;
    return !host.empty() && port > 0;
}

namespace
{
std::string send_request(TlsStream &tls, const std::string &method, const std::string &url,
                         const Headers &headers, const std::string &body, int timeout_ms)
{
    std::string host;
    std::string path;
    int port = 443;
    if (!split_url(url, host, port, path))
    {
        return "bad url";
    }
    if (!tls.connect(host, uint16_t(port), timeout_ms))
    {
        return tls.error().empty() ? "connect failed" : tls.error();
    }
    std::string req = method + " " + path + " HTTP/1.1\r\nHost: " + host +
                      "\r\nConnection: close\r\nAccept-Encoding: identity\r\n";
    for (const auto &[name, value] : headers)
    {
        req += name + ": " + value + "\r\n";
    }
    if (!body.empty() || method == "POST" || method == "PATCH" || method == "PUT")
    {
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;
    return tls.write_all(req.data(), req.size()) ? "" : "send failed";
}

// The budget is spent at the socket, including for headers, chunk sizes and trailers. A peer
// sending one byte at a time also has a deadline independent of the per-read socket timeout.
class BoundedInput
{
  public:
    BoundedInput(TlsStream &tls, size_t limit, const std::atomic<bool> &cancelled)
        : tls_(tls), remaining_(limit), cancelled_(cancelled)
    {
    }

    bool line(std::string &out, size_t limit)
    {
        out.clear();
        while (refill())
        {
            const size_t lf = pending_.find('\n');
            const size_t n = lf == std::string_view::npos ? pending_.size() : lf + 1;
            if (n > limit - out.size())
                return false;
            out.append(pending_.data(), n);
            pending_.remove_prefix(n);
            if (lf != std::string_view::npos)
            {
                if (!out.ends_with("\r\n"))
                    return false;
                out.resize(out.size() - 2);
                return out.find_first_of("\r\0", 0, 2) == std::string::npos;
            }
        }
        return false;
    }

    bool append(std::string &out, size_t count)
    {
        if (count > remaining_ + pending_.size())
            return false;
        while (count > 0 && refill())
        {
            const size_t n = std::min(count, pending_.size());
            out.append(pending_.data(), n);
            pending_.remove_prefix(n);
            count -= n;
        }
        return count == 0;
    }

    bool has_buffered_tail() const
    {
        return !pending_.empty();
    }

  private:
    bool refill()
    {
        if (!pending_.empty())
            return true;
        if (remaining_ == 0 || cancelled_.load() || std::chrono::steady_clock::now() >= deadline_)
            return false;
        const long n = tls_.read(buffer_, std::min(sizeof(buffer_), remaining_));
        if (n <= 0)
            return false;
        remaining_ -= size_t(n);
        pending_ = {buffer_, size_t(n)};
        return true;
    }

    TlsStream &tls_;
    size_t remaining_;
    const std::atomic<bool> &cancelled_;
    const std::chrono::steady_clock::time_point deadline_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    char buffer_[8192];
    std::string_view pending_;
};

bool equals_ci(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && strncasecmp(a.data(), b.data(), b.size()) == 0;
}

bool number(std::string_view text, size_t &value, int base)
{
    if (text.empty())
        return false;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value, base);
    return result.ptr == end && result.ec == std::errc{};
}

template <class Field> bool fields(BoundedInput &input, Field field)
{
    size_t left = 16384;
    std::string line;
    while (input.line(line, left))
    {
        left -= line.size() + 2;
        if (line.empty())
            return true;
        const std::string_view view(line);
        const size_t colon = view.find(':');
        if (colon == 0 || colon == view.npos || view.find_first_of(" \t") < colon)
            return false;
        auto value = view.substr(colon + 1);
        const size_t first = value.find_first_not_of(" \t");
        value = first == value.npos
                    ? std::string_view{}
                    : value.substr(first, value.find_last_not_of(" \t") - first + 1);
        if (!field(view.substr(0, colon), value))
            return false;
    }
    return false;
}

bool chunked_body(BoundedInput &input, std::string &out)
{
    std::string line;
    while (input.line(line, 1024))
    {
        size_t count = 0;
        if (!number(std::string_view(line).substr(0, line.find(';')), count, 16))
            return false;
        if (count == 0)
            return fields(input, [](auto, auto) { return true; });
        if (!input.append(out, count) || !input.line(line, 2) || !line.empty())
            return false;
    }
    return false;
}
} // namespace

Response get_bounded(const std::string &url, const Headers &headers, size_t max_wire_bytes,
                     const std::atomic<bool> &cancelled)
{
    if (cancelled.load() || max_wire_bytes == 0)
        return {0, {}, "check cancelled or over limit"};
    TlsStream tls;
    BoundedInput input(tls, max_wire_bytes, cancelled);
    if (auto error = send_request(tls, "GET", url, headers, {}, 5000); !error.empty())
        return {0, {}, std::move(error)};

    std::string line;
    size_t status = 0;
    if (!input.line(line, 1024) ||
        !(line.starts_with("HTTP/1.1 ") || line.starts_with("HTTP/1.0 ")) || line.size() < 12 ||
        (line.size() > 12 && line[12] != ' ') ||
        !number(std::string_view(line).substr(9, 3), status, 10) || status < 100 || status > 599)
        return {0, {}, "bad HTTP status"};
    if (status != 200)
        return {int(status), {}, {}};

    std::optional<size_t> length;
    bool chunked = false;
    const auto framing = [&](std::string_view key, std::string_view value)
    {
        if (equals_ci(key, "Content-Length"))
        {
            size_t bytes = 0;
            if (length || !number(value, bytes, 10))
                return false;
            length = bytes;
        }
        else if (equals_ci(key, "Transfer-Encoding"))
        {
            if (chunked || !equals_ci(value, "chunked"))
                return false;
            chunked = true;
        }
        else if (equals_ci(key, "Content-Range") ||
                 (equals_ci(key, "Content-Encoding") && !equals_ci(value, "identity")))
            return false;
        return true;
    };
    std::string body;
    if (!fields(input, framing) || length.has_value() == chunked ||
        !(chunked ? chunked_body(input, body) : input.append(body, *length)) ||
        input.has_buffered_tail() || cancelled.load())
        return {0, {}, "incomplete or invalid HTTP reply"};
    return {200, std::move(body), {}};
}

Response request(const std::string &method, const std::string &url, const Headers &headers,
                 const std::string &body)
{
    Response res;
    TlsStream tls;
    res.error = send_request(tls, method, url, headers, body, 15000);
    if (!res.error.empty())
    {
        return res;
    }

    std::string raw;
    char buf[16384];
    for (;;)
    {
        long n = tls.read(buf, sizeof(buf));
        if (n <= 0)
        {
            break;
        }
        raw.append(buf, size_t(n));
    }
    size_t head_end = raw.find("\r\n\r\n");
    if (head_end == std::string::npos || raw.compare(0, 5, "HTTP/") != 0)
    {
        res.error = raw.empty() ? "no reply" : "bad reply";
        return res;
    }
    res.status = std::atoi(raw.c_str() + raw.find(' ') + 1);
    std::string head = raw.substr(0, head_end);
    sync_utc_from_http_date(head);
    std::string payload = raw.substr(head_end + 4);
    bool chunked = false;
    size_t line = 0;
    while ((line = head.find("\r\n", line)) != std::string::npos)
    {
        line += 2;
        if (strncasecmp(head.c_str() + line, "transfer-encoding:", 18) == 0 &&
            head.find("chunked", line) < head.find("\r\n", line))
        {
            chunked = true;
        }
    }
    res.body = chunked ? decode_chunked(payload) : payload;
    return res;
}

Response download(const std::string &url, const std::string &path,
                  const std::function<void(size_t received, size_t total)> &progress)
{
    Response res;
    std::string target = url;
    for (int hop = 0; hop < 6; ++hop)
    {
        std::string host;
        std::string where;
        int port = 443;
        if (!split_url(target, host, port, where))
        {
            res.error = "bad url";
            return res;
        }
        TlsStream tls;
        if (!tls.connect(host, uint16_t(port)))
        {
            res.error = tls.error();
            return res;
        }
        const std::string req =
            "GET " + where + " HTTP/1.1\r\nHost: " + host +
            "\r\nConnection: close\r\nAccept-Encoding: identity\r\nUser-Agent: PSCord\r\n\r\n";
        if (!tls.write_all(req.data(), req.size()))
        {
            res.error = "send failed";
            return res;
        }

        std::string head;
        std::vector<char> storage(65536);
        char *buf = storage.data();
        size_t head_end = std::string::npos;
        while (head_end == std::string::npos)
        {
            const long n = tls.read(buf, storage.size());
            if (n <= 0)
            {
                res.error = head.empty() ? "no reply" : "bad reply";
                return res;
            }
            head.append(buf, size_t(n));
            head_end = head.find("\r\n\r\n");
            if (head_end == std::string::npos && head.size() > 65536)
            {
                res.error = "bad reply";
                return res;
            }
        }
        if (head.compare(0, 5, "HTTP/") != 0)
        {
            res.error = "bad reply";
            return res;
        }
        std::string body = head.substr(head_end + 4);
        head.resize(head_end);
        res.status = std::atoi(head.c_str() + head.find(' ') + 1);

        std::string location;
        size_t total = 0;
        bool chunked = false;
        for (size_t line = head.find("\r\n"); line != std::string::npos;
             line = head.find("\r\n", line))
        {
            line += 2;
            const size_t end = std::min(head.find("\r\n", line), head.size());
            const char *text = head.c_str() + line;
            const auto value = [&](size_t name_len)
            {
                size_t start = line + name_len;
                while (start < end && head[start] == ' ')
                    ++start;
                return head.substr(start, end - start);
            };
            if (strncasecmp(text, "location:", 9) == 0)
                location = value(9);
            else if (strncasecmp(text, "content-length:", 15) == 0)
                total = std::strtoull(value(15).c_str(), nullptr, 10);
            else if (strncasecmp(text, "transfer-encoding:", 18) == 0)
                chunked = value(18).find("chunked") != std::string::npos;
        }
        if (res.status >= 300 && res.status < 400 && !location.empty())
        {
            target = location;
            continue;
        }
        if (res.status < 200 || res.status >= 300)
        {
            for (long n; body.size() < 65536 && (n = tls.read(buf, storage.size())) > 0;)
                body.append(buf, size_t(n));
            res.body = std::move(body);
            return res;
        }

        std::FILE *file = std::fopen(path.c_str(), "wb");
        if (!file)
        {
            res.error = "cannot write " + path;
            return res;
        }
        // A chunked body is small (GitHub sends assets with a length), so it is decoded once at the
        // end.
        std::string pending = chunked ? body : std::string();
        size_t received = chunked ? 0 : body.size();
        bool ok = chunked || std::fwrite(body.data(), 1, body.size(), file) == body.size();
        if (progress)
            progress(received, total);
        while (ok && (total == 0 || received < total))
        {
            const long n = tls.read(buf, storage.size());
            if (n < 0)
            {
                ok = false;
                res.error = "download interrupted";
                break;
            }
            if (n == 0)
                break;
            if (chunked)
                pending.append(buf, size_t(n));
            else
                ok = std::fwrite(buf, 1, size_t(n), file) == size_t(n);
            received += size_t(n);
            if (progress)
                progress(received, total);
        }
        if (ok && chunked)
        {
            pending = decode_chunked(pending);
            ok = std::fwrite(pending.data(), 1, pending.size(), file) == pending.size();
        }
        ok = std::fclose(file) == 0 && ok;
        if (ok && total != 0 && received < total)
        {
            ok = false;
            res.error = "download incomplete";
        }
        if (!ok)
        {
            if (res.error.empty())
                res.error = "cannot write " + path;
            std::remove(path.c_str());
        }
        return res;
    }
    res.error = "too many redirects";
    return res;
}

} // namespace dc::net
