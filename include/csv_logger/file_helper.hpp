// A file sink: "<dir>/<name>.<boot>.log.<NNN>", NNN the first unused number
// when a file is opened and the next one after every rotation (it widens past
// 999). Whole lines only, one write() per line. A failed write closes the
// file (it may end in a partial line) and the next line opens a new one, so a
// good file never has a bad line in the middle.
#pragma once

#include "csv_logger/csv_logger.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace csv_log
{

// What file_helper needs from the file system; a test replaces it to inject
// faults (full disk, short write, EIO, power cut).
class file_backend
{
public:
    virtual ~file_backend() = default;
    virtual bool make_dirs(const std::string& dir) = 0;
    virtual bool exists(const std::string& path) = 0;
    // Creates the file, which must not exist. Returns a handle >= 0, or -errno.
    virtual int create(const std::string& path) = 0;
    // Appends; returns the bytes written (possibly fewer than n) or -errno.
    virtual int64_t write(int handle, const uint8_t* data, size_t n) = 0;
    virtual int sync(int handle) = 0;
    virtual void close(int handle) = 0;
};

class posix_backend final : public file_backend
{
public:
    bool make_dirs(const std::string& dir) override
    {
        std::string path;
        for (size_t i = 0; i <= dir.size(); ++i)
        {
            if (i == dir.size() || dir[i] == '/')
            {
                if (!path.empty() && ::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST)
                {
                    return false;
                }
            }
            if (i < dir.size())
            {
                path.push_back(dir[i]);
            }
        }
        return true;
    }
    bool exists(const std::string& path) override
    {
        struct stat st;
        return ::stat(path.c_str(), &st) == 0;
    }
    int create(const std::string& path) override
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_APPEND, 0644);
        return fd >= 0 ? fd : -errno;
    }
    int64_t write(int handle, const uint8_t* data, size_t n) override
    {
        const ssize_t w = ::write(handle, data, n);
        return w >= 0 ? int64_t(w) : -int64_t(errno);
    }
    int sync(int handle) override
    {
        return ::fsync(handle) == 0 ? 0 : -errno;
    }
    void close(int handle) override
    {
        ::close(handle);
    }
};

}  // namespace csv_log

class file_helper final : public csv_log::sink
{
public:
    static constexpr int64_t retry_period_us = 1000000;
    static constexpr int64_t sync_period_us = 5000000;

    // backend: nullptr = the POSIX file system.
    file_helper(std::string dir, std::string name, std::shared_ptr<csv_log::file_backend> backend = nullptr)
        : dir_(std::move(dir)),
          name_(std::move(name)),
          backend_(backend ? std::move(backend) : std::make_shared<csv_log::posix_backend>())
    {
        while (dir_.size() > 1 && dir_.back() == '/')
        {
            dir_.pop_back();
        }
    }
    file_helper(file_helper&& o) noexcept = default;
    ~file_helper() override
    {
        close_file();
    }

    const std::string& name() const override
    {
        return name_;
    }
    bool starts_new_file() const override
    {
        return handle_ < 0;
    }
    bool should_rotate(size_t next_bytes, size_t max_bytes, size_t max_lines) const override
    {
        if (handle_ < 0 || lines_ == 0)
        {
            return false;
        }
        // The header and a repeated row do not count: a limit smaller than
        // them would rotate forever.
        return (max_bytes && bytes_ + next_bytes > max_bytes) || (max_lines && body_lines_ >= max_lines);
    }
    void rotate() override
    {
        close_file();
    }
    // The path of the file being written ("" when none is open).
    const std::string& path() const
    {
        return path_;
    }
    bool write(csv_log::line_kind kind, std::string_view line) override
    {
        if (handle_ < 0 && !open_next())
        {
            ++stats_.dropped_lines;
            return false;
        }
        std::string out(line);
        out.push_back('\n');
        size_t done = 0;
        while (done < out.size())
        {
            const int64_t w = backend_->write(handle_, reinterpret_cast<const uint8_t*>(out.data()) + done,
                                              out.size() - done);
            if (w <= 0)
            {
                // Full disk or I/O error: the file may now end in a partial
                // line, so it is closed and the next line goes to a new one.
                ++stats_.write_errors;
                ++stats_.dropped_lines;
                close_file();
                return false;
            }
            done += size_t(w);
        }
        bytes_ += out.size();
        ++lines_;
        if (kind == csv_log::line_kind::row)
        {
            ++body_lines_;
        }
        return true;
    }
    void maintain(int64_t now_us) override
    {
        if (handle_ >= 0 && now_us - last_sync_us_ >= sync_period_us)
        {
            backend_->sync(handle_);
            last_sync_us_ = now_us;
        }
    }
    csv_log::sink_stats stats() const override
    {
        return stats_;
    }

private:
    bool open_next()
    {
        const int64_t now = csv_logger::now_us();
        if (failed_open_ && now - last_open_try_us_ < retry_period_us)
        {
            return false;
        }
        last_open_try_us_ = now;
        if (!backend_->make_dirs(dir_))
        {
            ++stats_.write_errors;
            failed_open_ = true;
            return false;
        }
        // The first unused number; a later open carries on from the last one.
        for (;;)
        {
            std::string path = dir_ + "/" + name_ + "." + std::to_string(csv_logger::boot_number()) + ".log.";
            std::string n = std::to_string(next_number_);
            if (n.size() < 3)
            {
                n.insert(0, 3 - n.size(), '0');
            }
            path += n;
            if (backend_->exists(path))
            {
                ++next_number_;
                continue;
            }
            const int h = backend_->create(path);
            if (h == -EEXIST)
            {
                ++next_number_;
                continue;
            }
            if (h < 0)
            {
                ++stats_.write_errors;
                failed_open_ = true;
                return false;
            }
            handle_ = h;
            path_ = std::move(path);
            ++next_number_;
            break;
        }
        failed_open_ = false;
        bytes_ = 0;
        lines_ = 0;
        body_lines_ = 0;
        last_sync_us_ = now;
        if (opened_once_)
        {
            ++stats_.rotations;
        }
        opened_once_ = true;
        return true;
    }
    void close_file()
    {
        if (handle_ >= 0)
        {
            backend_->close(handle_);
            handle_ = -1;
        }
    }

    std::string dir_;
    std::string name_;
    std::shared_ptr<csv_log::file_backend> backend_;
    int handle_ = -1;
    std::string path_;
    unsigned next_number_ = 0;
    size_t bytes_ = 0;
    size_t lines_ = 0;
    size_t body_lines_ = 0;
    bool opened_once_ = false;
    bool failed_open_ = false;
    int64_t last_open_try_us_ = 0;
    int64_t last_sync_us_ = 0;
    csv_log::sink_stats stats_;
};
