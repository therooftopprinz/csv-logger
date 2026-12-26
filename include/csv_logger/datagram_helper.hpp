// A datagram sink: every line is one datagram handed to send(); nothing is
// buffered or stored. A line the peer refuses, or that does not fit the MTU,
// is dropped and counted, never truncated.
//
// Datagram: "<device>.<name>.<boot> <M> <text>" with M = H (header of an
// every_row logger), C (header of an on_change logger), D (data row) or S
// (snapshot: the last row of an on_change logger, resent). The text is the
// CSV line without a newline.
#pragma once

#include "csv_logger/csv_logger.hpp"

#include <functional>
#include <string>

class datagram_helper final : public csv_log::sink
{
public:
    // send() returns false when the datagram was not accepted or the peer is
    // not ready (for example the USB channel is closed); it must not block.
    using send_fn = std::function<bool(const uint8_t*, size_t)>;

    // ready (optional): whether the peer is there; polled by
    // csv_logger::maintain() so a peer that comes back is noticed at once,
    // not only when the next line is sent.
    datagram_helper(std::string device, std::string name, send_fn send, size_t mtu,
                    std::function<bool()> ready = {})
        : device_(clean(std::move(device))),
          name_(clean(std::move(name))),
          send_(std::move(send)),
          ready_(std::move(ready)),
          mtu_(mtu)
    {
    }

    const std::string& name() const override
    {
        return name_;
    }
    bool periodic() const override
    {
        return true;
    }
    bool poll_ready() override
    {
        if (!ready_)
        {
            return stats_.peer_ready;
        }
        const bool r = ready_();
        if (r && !stats_.peer_ready)
        {
            ++stats_.connects;
        }
        stats_.peer_ready = r;
        return r;
    }
    bool write(csv_log::line_kind kind, std::string_view line) override
    {
        buf_.clear();
        buf_ += device_;
        buf_.push_back('.');
        buf_ += name_;
        buf_.push_back('.');
        csv_log::detail::append_u64(buf_, csv_logger::boot_number());
        buf_.push_back(' ');
        buf_.push_back(marker(kind));
        buf_.push_back(' ');
        buf_.append(line.data(), line.size());
        if (buf_.size() > mtu_)
        {
            ++stats_.oversize_lines;
            return false;
        }
        const bool ok = send_ && send_(reinterpret_cast<const uint8_t*>(buf_.data()), buf_.size());
        if (!ok)
        {
            ++stats_.dropped_lines;
            stats_.peer_ready = false;
            return false;
        }
        if (!stats_.peer_ready)
        {
            stats_.peer_ready = true;
            ++stats_.connects;
        }
        return true;
    }
    csv_log::sink_stats stats() const override
    {
        return stats_;
    }

private:
    static char marker(csv_log::line_kind kind)
    {
        switch (kind)
        {
        case csv_log::line_kind::header:
            return 'H';
        case csv_log::line_kind::header_change:
            return 'C';
        case csv_log::line_kind::row:
            return 'D';
        case csv_log::line_kind::snapshot:
            return 'S';
        }
        return 'D';
    }
    // Device and name are '.'/' '-free tokens: the phone splits the prefix on them.
    static std::string clean(std::string s)
    {
        for (char& c : s)
        {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-'))
            {
                c = '_';
            }
        }
        return s;
    }

    std::string device_;
    std::string name_;
    send_fn send_;
    std::function<bool()> ready_;
    size_t mtu_;
    std::string buf_;
    csv_log::sink_stats stats_;
};
