// ps5-discord - Keeps the background daemon in Payload Manager's autoload list.
// Copyright (C) 2026 Desstann
// SPDX-License-Identifier: MIT

#include "voice/autostart.hpp"

#include "dc/presence.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace voice::bg::autostart
{
namespace
{

constexpr size_t kTextLimit = 4u << 20;
constexpr mode_t kTextMode = 0644;
constexpr mode_t kPayloadMode = 0755;

std::string trimmed(const std::string &line)
{
    size_t begin = 0;
    size_t end = line.size();
    while (begin < end && (line[begin] == ' ' || line[begin] == '\t'))
    {
        ++begin;
    }
    while (end > begin && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r'))
    {
        --end;
    }
    return line.substr(begin, end - begin);
}

// pldmgr's list is one entry per line; "!<ms>" is a standalone pause entry,
// not a prefix on the following path.
std::string entry_key(const std::string &line)
{
    return trimmed(line);
}

// Iterate the lines of a text file without losing whether the last one ended
// with a newline. The callback returns true to stop.
template <typename Fn> void for_each_line(const std::string &text, Fn callback)
{
    size_t pos = 0;
    while (pos <= text.size())
    {
        const size_t newline = text.find('\n', pos);
        const size_t end = newline == std::string::npos ? text.size() : newline;
        if (callback(text.substr(pos, end - pos), newline == std::string::npos))
        {
            return;
        }
        if (newline == std::string::npos)
        {
            return;
        }
        pos = newline + 1;
    }
}

bool read_file(const std::string &path, std::string *out)
{
    out->clear();
    FILE *file = std::fopen(path.c_str(), "rb");
    if (!file)
    {
        return false;
    }
    char buffer[4096];
    bool ok = true;
    for (;;)
    {
        const size_t n = std::fread(buffer, 1, sizeof buffer, file);
        if (n != 0)
        {
            out->append(buffer, n);
            if (out->size() > kTextLimit)
            {
                ok = false;
                break;
            }
        }
        if (n != sizeof buffer)
        {
            if (std::ferror(file))
            {
                ok = false;
            }
            break;
        }
    }
    std::fclose(file);
    return ok;
}

bool write_all(int fd, const char *data, size_t size)
{
    size_t done = 0;
    while (done < size)
    {
        const ssize_t n = ::write(fd, data + done, size - done);
        if (n <= 0)
        {
            return false;
        }
        done += size_t(n);
    }
    return true;
}

bool write_atomic(const std::string &path, const std::string &data, mode_t mode)
{
    const std::string temp = path + ".pscord.tmp." + std::to_string(::getpid());
    ::unlink(temp.c_str());
    const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0)
    {
        return false;
    }
    bool ok = write_all(fd, data.data(), data.size());
    if (::fchmod(fd, mode) != 0)
    {
        ok = false;
    }
    // Best effort: config text is small and pldmgr can be restarted.
    ::fsync(fd);
    if (::close(fd) != 0)
    {
        ok = false;
    }
    if (ok && ::rename(temp.c_str(), path.c_str()) != 0)
    {
        ok = false;
    }
    if (!ok)
    {
        ::unlink(temp.c_str());
    }
    return ok;
}

bool backup_once(const std::string &path)
{
    const std::string backup = path + ".pscord.bak";
    if (::access(backup.c_str(), F_OK) == 0 || ::access(path.c_str(), F_OK) != 0)
    {
        return true;
    }
    std::string text;
    if (!read_file(path, &text))
    {
        return false;
    }
    return write_atomic(backup, text, kTextMode);
}

bool read_block(int fd, char *buffer, size_t capacity, size_t *size)
{
    size_t done = 0;
    while (done < capacity)
    {
        const ssize_t n = ::read(fd, buffer + done, capacity - done);
        if (n < 0)
        {
            return false;
        }
        if (n == 0)
        {
            break;
        }
        done += size_t(n);
    }
    *size = done;
    return true;
}

bool same_contents(const std::string &left, const std::string &right)
{
    const int a = ::open(left.c_str(), O_RDONLY);
    const int b = ::open(right.c_str(), O_RDONLY);
    if (a < 0 || b < 0)
    {
        if (a >= 0)
        {
            ::close(a);
        }
        if (b >= 0)
        {
            ::close(b);
        }
        return false;
    }
    bool same = true;
    char ba[64 * 1024];
    char bb[64 * 1024];
    for (;;)
    {
        size_t na = 0;
        size_t nb = 0;
        if (!read_block(a, ba, sizeof ba, &na) || !read_block(b, bb, sizeof bb, &nb) || na != nb ||
            (na != 0 && std::memcmp(ba, bb, na) != 0))
        {
            same = false;
            break;
        }
        if (na == 0)
        {
            break;
        }
    }
    ::close(a);
    ::close(b);
    return same;
}

bool copy_file(const std::string &source, const std::string &destination)
{
    const int in = ::open(source.c_str(), O_RDONLY);
    if (in < 0)
    {
        return false;
    }
    const std::string temp = destination + ".pscord.tmp." + std::to_string(::getpid());
    ::unlink(temp.c_str());
    const int out = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL, kPayloadMode);
    if (out < 0)
    {
        ::close(in);
        return false;
    }
    bool ok = true;
    char buffer[64 * 1024];
    for (;;)
    {
        const ssize_t n = ::read(in, buffer, sizeof buffer);
        if (n < 0)
        {
            ok = false;
            break;
        }
        if (n == 0)
        {
            break;
        }
        if (!write_all(out, buffer, size_t(n)))
        {
            ok = false;
            break;
        }
    }
    if (::fchmod(out, kPayloadMode) != 0)
    {
        ok = false;
    }
    ::fsync(out);
    if (::close(out) != 0)
    {
        ok = false;
    }
    if (::close(in) != 0)
    {
        ok = false;
    }
    if (ok && ::rename(temp.c_str(), destination.c_str()) != 0)
    {
        ok = false;
    }
    if (!ok)
    {
        ::unlink(temp.c_str());
    }
    return ok;
}

// The installed app copy is the freshest one; /app0 is the same folder while
// the app runs, and the data copy is the last one the app sent us.
std::string source_for(const std::string &destination)
{
    const std::string installed =
        std::string("/data/homebrew/") + dc::presence::kAppTitleId + "/payload/bg-voice.elf";
    const std::string candidates[] = {
        installed,
        "/app0/payload/bg-voice.elf",
        "/data/ps5discord/bg-voice.elf",
    };
    for (const std::string &path : candidates)
    {
        if (path == destination)
        {
            continue;
        }
        struct stat st
        {
        };
        if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
        {
            return path;
        }
    }
    return {};
}

bool read_optional(const std::string &path, std::string *out)
{
    out->clear();
    if (::access(path.c_str(), F_OK) != 0)
    {
        return true;
    }
    return read_file(path, out);
}

} // namespace

bool has_entry(const std::string &autoload, const std::string &entry)
{
    bool found = false;
    for_each_line(autoload,
                  [&](const std::string &line, bool)
                  {
                      if (entry_key(line) == entry)
                      {
                          found = true;
                          return true;
                      }
                      return false;
                  });
    return found;
}

std::string add_entry(const std::string &autoload, const std::string &entry)
{
    if (has_entry(autoload, entry))
    {
        return autoload;
    }
    std::string out = autoload;
    if (!out.empty() && out.back() != '\n')
    {
        out.push_back('\n');
    }
    out += entry;
    out.push_back('\n');
    return out;
}

std::string remove_entry(const std::string &autoload, const std::string &entry)
{
    std::string out;
    for_each_line(autoload,
                  [&](const std::string &line, bool last)
                  {
                      if (entry_key(line) != entry)
                      {
                          out += line;
                          if (!last)
                          {
                              out.push_back('\n');
                          }
                      }
                      return false;
                  });
    return out;
}

std::string config_get(const std::string &config, const std::string &key)
{
    std::string found;
    for_each_line(config,
                  [&](const std::string &line, bool)
                  {
                      std::string bare = line;
                      if (!bare.empty() && bare.back() == '\r')
                      {
                          bare.pop_back();
                      }
                      if (bare.size() > key.size() && bare.compare(0, key.size(), key) == 0 &&
                          bare[key.size()] == '=')
                      {
                          found = bare.substr(key.size() + 1);
                          return true;
                      }
                      return false;
                  });
    return found;
}

std::string config_set(const std::string &config, const std::string &key, const std::string &value)
{
    std::string out;
    bool seen = false;
    for_each_line(config,
                  [&](const std::string &line, bool last)
                  {
                      std::string bare = line;
                      if (!bare.empty() && bare.back() == '\r')
                      {
                          bare.pop_back();
                      }
                      if (bare.size() > key.size() && bare.compare(0, key.size(), key) == 0 &&
                          bare[key.size()] == '=')
                      {
                          out += key;
                          out.push_back('=');
                          out += value;
                          out.push_back('\n');
                          seen = true;
                      }
                      else
                      {
                          out += line;
                          if (!last)
                          {
                              out.push_back('\n');
                          }
                      }
                      return false;
                  });
    if (!seen)
    {
        if (!out.empty() && out.back() != '\n')
        {
            out.push_back('\n');
        }
        out += key;
        out.push_back('=');
        out += value;
        out.push_back('\n');
    }
    return out;
}

bool enabled()
{
    return ::access(kFlagPath, F_OK) == 0;
}

Status status()
{
    Status result;
    result.enabled = enabled();
    std::string config;
    if (read_file(kConfigPath, &config))
    {
        result.autoload = config_get(config, "AUTOLOAD_ENABLED") == "1";
    }
    std::string autoload;
    if (read_file(kAutoloadPath, &autoload))
    {
        result.entry = has_entry(autoload, kPayloadPath);
    }
    result.payload = ::access(kPayloadPath, R_OK) == 0;
    const std::string source = source_for(kPayloadPath);
    result.current = result.payload && (source.empty() || same_contents(source, kPayloadPath));
    return result;
}

bool sync()
{
    if (!enabled())
    {
        return true;
    }
    struct stat dir
    {
    };
    if (::stat(kPldmgrDir, &dir) != 0 || !S_ISDIR(dir.st_mode))
    {
        std::fprintf(stderr, "[autostart] %s is missing; not registered\n", kPldmgrDir);
        return false;
    }

    // Record the previous pldmgr flag before the first edit so disable can put
    // it back; pldmgr's own default is off.
    if (::access(kStatePath, F_OK) != 0)
    {
        std::string config;
        if (!read_optional(kConfigPath, &config))
        {
            std::fprintf(stderr, "[autostart] cannot read %s\n", kConfigPath);
            return false;
        }
        std::string previous = config_get(config, "AUTOLOAD_ENABLED");
        if (previous != "0" && previous != "1")
        {
            previous = "0";
        }
        const std::string state = "AUTOLOAD_ENABLED=" + previous + "\n";
        if (!write_atomic(kStatePath, state, kTextMode))
        {
            std::fprintf(stderr, "[autostart] cannot write %s\n", kStatePath);
            return false;
        }
    }

    // Payload first: never publish an entry pointing at a missing file.
    const std::string source = source_for(kPayloadPath);
    bool copied = false;
    if (!source.empty() && !same_contents(source, kPayloadPath))
    {
        if (!copy_file(source, kPayloadPath))
        {
            std::fprintf(stderr, "[autostart] cannot copy %s\n", source.c_str());
            return false;
        }
        copied = true;
    }
    if (::access(kPayloadPath, R_OK) != 0)
    {
        std::fprintf(stderr, "[autostart] no payload at %s and no app copy to use\n", kPayloadPath);
        return false;
    }

    std::string autoload;
    if (!read_optional(kAutoloadPath, &autoload))
    {
        std::fprintf(stderr, "[autostart] cannot read %s\n", kAutoloadPath);
        return false;
    }
    const std::string wanted_autoload = add_entry(autoload, kPayloadPath);
    const bool entry_added = wanted_autoload != autoload;
    if (entry_added &&
        (!backup_once(kAutoloadPath) || !write_atomic(kAutoloadPath, wanted_autoload, kTextMode)))
    {
        std::fprintf(stderr, "[autostart] cannot update %s\n", kAutoloadPath);
        return false;
    }

    std::string config;
    if (!read_optional(kConfigPath, &config))
    {
        std::fprintf(stderr, "[autostart] cannot read %s\n", kConfigPath);
        return false;
    }
    const std::string wanted_config = config_set(config, "AUTOLOAD_ENABLED", "1");
    const bool config_changed = wanted_config != config;
    if (config_changed &&
        (!backup_once(kConfigPath) || !write_atomic(kConfigPath, wanted_config, kTextMode)))
    {
        std::fprintf(stderr, "[autostart] cannot update %s\n", kConfigPath);
        return false;
    }

    if (copied)
    {
        std::fprintf(stderr, "[autostart] copied %s to %s\n", source.c_str(), kPayloadPath);
    }
    if (entry_added)
    {
        std::fprintf(stderr, "[autostart] added %s to autoload.txt\n", kPayloadPath);
    }
    if (config_changed)
    {
        std::fprintf(stderr, "[autostart] enabled AUTOLOAD_ENABLED\n");
    }
    if (!copied && !entry_added && !config_changed)
    {
        std::fprintf(stderr, "[autostart] registered (no changes)\n");
    }
    return true;
}

bool unregister()
{
    bool ok = true;
    if (::unlink(kFlagPath) != 0 && errno != ENOENT)
    {
        ok = false;
    }

    std::string previous = "0";
    std::string state;
    if (read_file(kStatePath, &state))
    {
        const std::string value = config_get(state, "AUTOLOAD_ENABLED");
        if (value == "0" || value == "1")
        {
            previous = value;
        }
    }

    std::string autoload;
    if (::access(kAutoloadPath, F_OK) == 0)
    {
        if (!read_file(kAutoloadPath, &autoload))
        {
            ok = false;
        }
        else
        {
            const std::string wanted = remove_entry(autoload, kPayloadPath);
            if (wanted != autoload &&
                (!backup_once(kAutoloadPath) || !write_atomic(kAutoloadPath, wanted, kTextMode)))
            {
                std::fprintf(stderr, "[autostart] cannot update %s\n", kAutoloadPath);
                ok = false;
            }
        }
    }

    std::string config;
    if (::access(kConfigPath, F_OK) == 0)
    {
        if (!read_file(kConfigPath, &config))
        {
            ok = false;
        }
        else
        {
            const std::string wanted = config_set(config, "AUTOLOAD_ENABLED", previous);
            if (wanted != config &&
                (!backup_once(kConfigPath) || !write_atomic(kConfigPath, wanted, kTextMode)))
            {
                std::fprintf(stderr, "[autostart] cannot update %s\n", kConfigPath);
                ok = false;
            }
        }
    }

    if (::unlink(kPayloadPath) != 0 && errno != ENOENT)
    {
        ok = false;
    }
    if (::unlink(kStatePath) != 0 && errno != ENOENT)
    {
        ok = false;
    }
    std::fprintf(stderr, "[autostart] unregistered\n");
    return ok;
}

} // namespace voice::bg::autostart
