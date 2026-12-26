// The interface between csv_logger and where its lines go.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace csv_log
{

enum class line_kind : uint8_t
{
    header,         // the column names (an every_row logger)
    header_change,  // the column names of an on_change logger: the reader repeats the last row when it rotates
    row,       // a data row
    snapshot,  // the last row of an on_change logger, resent so a late reader is complete
};

struct sink_stats
{
    uint64_t dropped_lines = 0;   // refused by the peer, or lost to an I/O error
    uint64_t oversize_lines = 0;  // longer than the datagram MTU (never truncated)
    uint64_t write_errors = 0;    // file sinks: failed writes and opens
    uint64_t rotations = 0;       // file sinks: files started after the first
    uint64_t connects = 0;        // datagram sinks: times the peer went from not ready to ready
    bool peer_ready = true;       // datagram sinks: the last send was accepted
};

// A sink writes whole lines (no trailing newline; the sink adds its own
// framing). Every call comes from csv_logger under its lock.
class sink
{
public:
    virtual ~sink() = default;
    virtual const std::string& name() const = 0;
    // True: the line went out. False: it was dropped (and counted).
    virtual bool write(line_kind kind, std::string_view line) = 0;
    // File sinks: the next write starts a new file, so the logger writes the
    // header (and the repeated last row) first.
    virtual bool starts_new_file() const
    {
        return false;
    }
    // File sinks: a line of next_bytes would pass a limit (0 = no limit).
    virtual bool should_rotate(size_t /*next_bytes*/, size_t /*max_bytes*/, size_t /*max_lines*/) const
    {
        return false;
    }
    // File sinks: close the current file; the next write opens the next one.
    virtual void rotate()
    {
    }
    // Datagram sinks: the logger resends the header every 60 s and the
    // snapshot every 10 s, and whenever the peer becomes ready.
    virtual bool periodic() const
    {
        return false;
    }
    // Datagram sinks: false while the peer is known not to be there (polled
    // by maintain() without sending anything).
    virtual bool poll_ready()
    {
        return true;
    }
    // From csv_logger::maintain(): file sinks sync, datagram sinks nothing.
    virtual void maintain(int64_t /*now_us*/)
    {
    }
    virtual sink_stats stats() const = 0;
};

}  // namespace csv_log
