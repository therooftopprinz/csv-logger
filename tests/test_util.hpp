// A tiny test harness and an in-memory file backend with fault injection.
#pragma once

#include "csv_logger/file_helper.hpp"

#include <cstdio>
#include <iostream>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

inline int g_failures = 0;
#define CHECK(cond)                                                                   \
    do                                                                                \
    {                                                                                 \
        if (!(cond))                                                                  \
        {                                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)
#define CHECK_EQ(a, b)                                                                          \
    do                                                                                          \
    {                                                                                           \
        const auto va_ = (a);                                                                   \
        const auto vb_ = (b);                                                                   \
        if (!(va_ == vb_))                                                                      \
        {                                                                                       \
            std::cerr << __FILE__ << ":" << __LINE__ << ": CHECK_EQ failed: " << #a << " == " << #b \
                      << "\n  left:  [" << va_ << "]\n  right: [" << vb_ << "]\n";              \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)
#define TEST_MAIN_END() \
    do                  \
    {                   \
        std::fprintf(stderr, g_failures ? "FAILED: %d\n" : "ok\n", g_failures); \
        return g_failures ? 1 : 0;                                              \
    } while (0)

inline int64_t g_clock_us = 1000;
inline int64_t fake_clock()
{
    return g_clock_us;
}

inline std::vector<std::string> split_lines(const std::string& s)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (start < s.size())
    {
        const size_t nl = s.find('\n', start);
        if (nl == std::string::npos)
        {
            out.push_back(s.substr(start));  // a partial last line
            break;
        }
        out.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

// Files in memory. Faults: capacity (full disk), max_chunk (short writes),
// fail_write_at (EIO on the n-th write call), cut_after (power cut: that
// many bytes in total reach the files, the last write is partial, and every
// later call fails).
class mem_backend final : public csv_log::file_backend
{
public:
    std::map<std::string, std::string> files;
    std::map<int, std::string> handles;
    int next_handle = 3;
    int64_t capacity = -1;
    int64_t max_chunk = -1;
    int fail_write_at = -1;
    int64_t cut_after = -1;
    bool dead = false;
    int writes = 0;
    int64_t total = 0;
    int fail_create = 0;  // fail this many creates with EACCES

    bool make_dirs(const std::string&) override
    {
        return !dead;
    }
    bool exists(const std::string& path) override
    {
        return files.count(path) != 0;
    }
    int create(const std::string& path) override
    {
        if (dead)
        {
            return -EIO;
        }
        if (fail_create > 0)
        {
            --fail_create;
            return -EACCES;
        }
        if (files.count(path))
        {
            return -EEXIST;
        }
        files[path] = "";
        handles[next_handle] = path;
        return next_handle++;
    }
    int64_t write(int handle, const uint8_t* data, size_t n) override
    {
        if (dead)
        {
            return -EIO;
        }
        ++writes;
        if (fail_write_at >= 0 && writes == fail_write_at)
        {
            return -EIO;
        }
        size_t take = n;
        if (max_chunk >= 0 && take > size_t(max_chunk))
        {
            take = size_t(max_chunk);
        }
        if (capacity >= 0)
        {
            if (total >= capacity)
            {
                return -ENOSPC;
            }
            if (int64_t(take) > capacity - total)
            {
                take = size_t(capacity - total);
            }
        }
        if (cut_after >= 0 && int64_t(take) >= cut_after - total)
        {
            take = size_t(cut_after - total);
            files[handles[handle]].append(reinterpret_cast<const char*>(data), take);
            total += int64_t(take);
            dead = true;
            return int64_t(take);  // the process is gone before it can ask again
        }
        files[handles[handle]].append(reinterpret_cast<const char*>(data), take);
        total += int64_t(take);
        return int64_t(take);
    }
    int sync(int) override
    {
        return dead ? -EIO : 0;
    }
    void close(int handle) override
    {
        handles.erase(handle);
    }
};
