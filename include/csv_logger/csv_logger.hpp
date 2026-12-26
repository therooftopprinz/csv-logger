// csv-logger: one CSV stream per logger, written to a sink (a datagram
// callback or a file). Header-only C++17, no dependency beyond the standard
// library; formatting uses no printf and no floats.
//
//   csv_logger::set_boot_number(5102);                 // once, at startup
//   csv_logger c6_tx(datagram_helper("rov", "c6_tx", send_fn, mtu));
//   c6_tx.set_header({"ether_pkt", "air_pkt"});
//   c6_tx.set_mode(csv_logger::on_change);
//   c6_tx.batch_begin();                               // stamps boot_us
//   c6_tx.column(0, s.ether_pkt);
//   c6_tx.column(1, s.air_pkt);
//   c6_tx.batch_end();                                 // one row
//
// Column 0 of every row is hidden: boot_us, the logger clock at batch_begin
// (or at the call, for a column() outside a batch). The user columns follow;
// index 0 of column() is the first of them.
#pragma once

#include "csv_logger/format.hpp"
#include "csv_logger/sink.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

class csv_logger
{
public:
    enum mode_t
    {
        every_row,  // every batch_end() writes a row
        on_change,  // only when a value differs from the last row
    };

    using fixed = csv_log::fixed;
    // Microseconds since boot (monotonic). A plain function, so any thread
    // may read it without a lock.
    using clock_fn = int64_t (*)();

    struct logger_stats
    {
        uint64_t rows = 0;                // rows the sink accepted
        uint64_t dropped_lines = 0;       // see csv_log::sink_stats
        uint64_t oversize_lines = 0;
        uint64_t write_errors = 0;
        uint64_t rotations = 0;
        uint64_t connects = 0;
        uint64_t unfinished_batches = 0;  // batch_begin() while a batch was open
        uint64_t stray_batch_ends = 0;    // batch_end() without a batch
        uint64_t bad_columns = 0;         // column() beyond the header
        bool peer_ready = true;
    };

    // Header resend periods of a periodic (datagram) sink.
    static constexpr int64_t header_period_us = 60 * 1000000LL;
    static constexpr int64_t snapshot_period_us = 10 * 1000000LL;
    static constexpr size_t max_columns = 256;

    // Set once at startup, before any logger exists: an increasing number per
    // boot of the board (an NVS counter on the P4s). It is part of every
    // file name and datagram prefix.
    static void set_boot_number(uint32_t boot)
    {
        state().boot.store(boot);
        state().boot_set.store(true);
    }
    static uint32_t boot_number()
    {
        return state().boot.load();
    }
    static bool boot_number_set()
    {
        return state().boot_set.load();
    }
    // For tests.
    static void clear_boot_number()
    {
        state().boot_set.store(false);
        state().boot.store(0);
    }
    // The clock for every logger (default: steady_clock, microseconds; on the
    // P4 that is esp_timer, so since boot). nullptr restores the default.
    static void set_clock(clock_fn fn)
    {
        state().clock.store(fn ? fn : &default_clock);
    }
    static int64_t now_us()
    {
        return state().clock.load()();
    }

    // Every logger's periodic work: datagram sinks resend headers and
    // snapshots, file sinks sync. Call it from the host's own tick (2 s on
    // the P4s); no thread is started here.
    static void maintain()
    {
        registry& r = reg();
        std::lock_guard<std::mutex> lock(r.m);
        const int64_t now = now_us();
        for (csv_logger* l : r.loggers)
        {
            l->maintain_one(now);
        }
    }

    template <class Helper>
    explicit csv_logger(Helper helper)
        : sink_(std::make_unique<Helper>(std::move(helper)))
    {
        assert(boot_number_set() && "csv_logger::set_boot_number() before the first logger");
        registry& r = reg();
        std::lock_guard<std::mutex> lock(r.m);
        r.loggers.push_back(this);
    }
    csv_logger(const csv_logger&) = delete;
    csv_logger& operator=(const csv_logger&) = delete;
    ~csv_logger()
    {
        registry& r = reg();
        std::lock_guard<std::mutex> lock(r.m);
        r.loggers.erase(std::remove(r.loggers.begin(), r.loggers.end(), this), r.loggers.end());
    }

    // The user column names (boot_us is added in front). Set before the
    // first row: a file gets the header when it is created, a datagram sink
    // sends it when the peer is ready and every 60 s. With a header, column()
    // beyond it is refused; without one the columns grow with the highest index.
    void set_header(std::vector<std::string> columns)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        header_cols_ = std::move(columns);
        header_line_ = "boot_us";
        for (const std::string& c : header_cols_)
        {
            header_line_.push_back(',');
            csv_log::detail::append_text(header_line_, c);
        }
        has_header_ = true;
        if (cur_.size() < header_cols_.size())
        {
            cur_.resize(header_cols_.size());
        }
        last_header_us_ = never;  // a periodic sink sends it at the next maintain()
    }
    void set_mode(mode_t mode)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        mode_ = mode;
    }
    // File sinks: start a new file before it would pass this many bytes or
    // lines (0 = no limit). The header and the repeated row of a new file do
    // not count against the limit.
    void set_max_size(size_t bytes)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        max_size_ = bytes;
    }
    void set_max_line(size_t lines)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        max_line_ = lines;
    }

    // A batch is one row: column() only stages values until batch_end(),
    // which writes exactly one row stamped with the time of batch_begin().
    // The logger is locked in between, so keep a batch short and do not
    // block in it. Batches do not nest: a batch_begin() inside a batch drops
    // the staged values and is counted as unfinished.
    void batch_begin()
    {
        m_.lock();
        if (in_batch_)
        {
            m_.unlock();  // the same thread, still holding the first lock
            ++unfinished_batches_;
        }
        in_batch_ = true;
        batch_time_us_ = now_us();
        pend_ = cur_;
    }
    void batch_end()
    {
        m_.lock();
        if (!in_batch_)
        {
            ++stray_batch_ends_;
            m_.unlock();
            return;
        }
        in_batch_ = false;
        finish_row(batch_time_us_);
        m_.unlock();  // our lock
        m_.unlock();  // the one batch_begin() holds
    }

    template <class T>
    std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>> column(size_t idx, T v)
    {
        std::string text;
        if constexpr (std::is_signed_v<T>)
        {
            csv_log::detail::append_i64(text, int64_t(v));
        }
        else
        {
            csv_log::detail::append_u64(text, uint64_t(v));
        }
        set_cell(idx, std::move(text));
    }
    void column(size_t idx, bool v)
    {
        set_cell(idx, v ? "1" : "0");
    }
    void column(size_t idx, fixed v)
    {
        std::string text;
        csv_log::detail::append_fixed(text, v);
        set_cell(idx, std::move(text));
    }
    void column(size_t idx, std::string_view v)
    {
        std::string text;
        csv_log::detail::append_text(text, v);
        set_cell(idx, std::move(text));
    }
    void column(size_t idx, const char* v)
    {
        column(idx, std::string_view(v ? v : ""));
    }
    void column(size_t idx, const std::string& v)
    {
        column(idx, std::string_view(v));
    }

    logger_stats stats() const
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        const csv_log::sink_stats s = sink_->stats();
        logger_stats out;
        out.rows = rows_;
        out.dropped_lines = s.dropped_lines;
        out.oversize_lines = s.oversize_lines;
        out.write_errors = s.write_errors;
        out.rotations = s.rotations;
        out.connects = s.connects;
        out.peer_ready = s.peer_ready;
        out.unfinished_batches = unfinished_batches_;
        out.stray_batch_ends = stray_batch_ends_;
        out.bad_columns = bad_columns_;
        return out;
    }
    const std::string& name() const
    {
        return sink_->name();
    }

private:
    struct registry
    {
        std::mutex m;
        std::vector<csv_logger*> loggers;
    };
    struct global_state
    {
        std::atomic<uint32_t> boot{0};
        std::atomic<bool> boot_set{false};
        std::atomic<clock_fn> clock{&default_clock};
    };
    static int64_t default_clock()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    static global_state& state()
    {
        static global_state s;
        return s;
    }
    static registry& reg()
    {
        static registry r;
        return r;
    }

    // Outside a batch a column writes a row of its own; inside, it stages.
    void set_cell(size_t idx, std::string text)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        const bool batched = in_batch_;
        std::vector<std::string>& cells = batched ? pend_ : cur_;
        if (idx >= (has_header_ ? header_cols_.size() : max_columns))
        {
            ++bad_columns_;
            return;
        }
        if (idx >= cells.size())
        {
            cells.resize(idx + 1);
        }
        if (batched)
        {
            cells[idx] = std::move(text);
            return;
        }
        pend_ = cur_;
        if (idx >= pend_.size())
        {
            pend_.resize(idx + 1);
        }
        pend_[idx] = std::move(text);
        finish_row(now_us());
    }

    // pend_ holds the new values. Writes the row (or not, in on_change mode
    // when nothing changed) and makes pend_ the current row.
    void finish_row(int64_t time_us)
    {
        const size_t n = has_header_ ? header_cols_.size() : std::max(pend_.size(), cur_.size());
        pend_.resize(n);
        cur_.resize(n);
        const bool changed = !have_row_ || pend_ != cur_;
        if (mode_ == on_change && !changed)
        {
            return;
        }
        std::string row;
        csv_log::detail::append_i64(row, time_us);
        for (const std::string& c : pend_)
        {
            row.push_back(',');
            row += c;
        }
        cur_ = pend_;
        const bool had_row = have_row_;
        write_row(row, had_row);
        last_row_ = std::move(row);
        have_row_ = true;
    }

    // The file preamble: a new file starts with the header and, for an
    // on_change logger, the last row, so every file stands alone.
    void write_row(const std::string& row, bool had_row)
    {
        bool rotated = false;
        if (sink_->should_rotate(row.size() + 1, max_size_, max_line_))
        {
            sink_->rotate();
            rotated = true;
        }
        if (rotated || sink_->starts_new_file())
        {
            if (has_header_ && !sink_->write(header_kind(), header_line_))
            {
                return;
            }
            if (mode_ == on_change && had_row)
            {
                sink_->write(csv_log::line_kind::snapshot, last_row_);
            }
        }
        // A row that goes out does not set ready_: after the peer came back,
        // maintain() must still see the edge and send the header (a reader
        // drops rows until it has one).
        if (sink_->write(csv_log::line_kind::row, row))
        {
            ++rows_;
        }
        else
        {
            ready_ = false;
        }
    }

    // Periodic sinks only: the header every 60 s and when the peer becomes
    // ready, the snapshot (the last row of an on_change logger) every 10 s and
    // when the peer becomes ready.
    void maintain_one(int64_t now)
    {
        std::lock_guard<std::recursive_mutex> lock(m_);
        sink_->maintain(now);
        if (!sink_->periodic())
        {
            return;
        }
        if (!sink_->poll_ready())
        {
            ready_ = false;
            return;
        }
        bool became_ready = false;
        if (has_header_ && (!ready_ || now - last_header_us_ >= header_period_us))
        {
            if (sink_->write(header_kind(), header_line_))
            {
                last_header_us_ = now;
                became_ready = !ready_;
                ready_ = true;
            }
            else
            {
                ready_ = false;
            }
        }
        else if (!has_header_ && !ready_)
        {
            // No header to probe with: the next row decides.
            ready_ = true;
            became_ready = true;
        }
        if (ready_ && mode_ == on_change && have_row_ &&
            (became_ready || now - last_snapshot_us_ >= snapshot_period_us))
        {
            if (sink_->write(csv_log::line_kind::snapshot, last_row_))
            {
                last_snapshot_us_ = now;
            }
            else
            {
                ready_ = false;
            }
        }
    }

    csv_log::line_kind header_kind() const
    {
        return mode_ == on_change ? csv_log::line_kind::header_change : csv_log::line_kind::header;
    }

    std::unique_ptr<csv_log::sink> sink_;
    mutable std::recursive_mutex m_;
    mode_t mode_ = every_row;
    size_t max_size_ = 0;
    size_t max_line_ = 0;
    bool has_header_ = false;
    std::vector<std::string> header_cols_;
    std::string header_line_;
    std::vector<std::string> cur_;   // the last row's cells
    std::vector<std::string> pend_;  // the batch being staged
    std::string last_row_;
    bool have_row_ = false;
    bool in_batch_ = false;
    int64_t batch_time_us_ = 0;
    bool ready_ = false;
    static constexpr int64_t never = INT64_MIN / 2;
    int64_t last_header_us_ = never;
    int64_t last_snapshot_us_ = never;
    uint64_t rows_ = 0;
    uint64_t unfinished_batches_ = 0;
    uint64_t stray_batch_ends_ = 0;
    uint64_t bad_columns_ = 0;
};
