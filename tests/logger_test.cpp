// Core behavior against a capturing sink: header, hidden time column,
// batching, modes, columns, threads.
#include "csv_logger/csv_logger.hpp"

#include <memory>
#include <thread>

#include "test_util.hpp"

struct capture
{
    std::vector<std::pair<csv_log::line_kind, std::string>> lines;
    bool accept = true;
    std::vector<std::string> rows() const
    {
        std::vector<std::string> out;
        for (const auto& l : lines)
        {
            if (l.first == csv_log::line_kind::row)
            {
                out.push_back(l.second);
            }
        }
        return out;
    }
};

class capture_sink final : public csv_log::sink
{
public:
    explicit capture_sink(std::shared_ptr<capture> c) : c_(std::move(c)) {}
    const std::string& name() const override { return name_; }
    bool write(csv_log::line_kind k, std::string_view line) override
    {
        if (!c_->accept)
        {
            ++stats_.dropped_lines;
            return false;
        }
        c_->lines.emplace_back(k, std::string(line));
        return true;
    }
    csv_log::sink_stats stats() const override { return stats_; }

private:
    std::shared_ptr<capture> c_;
    std::string name_ = "capture";
    csv_log::sink_stats stats_;
};

static void test_batch_and_header()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b", "c"});
    g_clock_us = 5000;
    l.batch_begin();
    g_clock_us = 9000;  // the row is stamped at batch_begin
    l.column(0, uint64_t(1));
    l.column(1, int64_t(-2));
    l.column(2, "x,y");
    l.batch_end();
    CHECK_EQ(cap->rows().size(), size_t(1));
    CHECK_EQ(cap->rows()[0], "5000,1,-2,\"x,y\"");
    CHECK_EQ(l.stats().rows, uint64_t(1));
}

static void test_unbatched_columns_emit_rows()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b"});
    g_clock_us = 100;
    l.column(0, 1);
    g_clock_us = 200;
    l.column(1, 2);
    auto rows = cap->rows();
    CHECK_EQ(rows.size(), size_t(2));
    CHECK_EQ(rows[0], "100,1,");   // the other column has no value yet
    CHECK_EQ(rows[1], "200,1,2");  // and keeps its last value
}

static void test_batch_stages_until_end()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b", "c", "d"});
    l.batch_begin();
    l.column(0, 1);
    l.column(1, 2);
    l.column(2, 3);
    l.column(3, 4);
    CHECK_EQ(cap->rows().size(), size_t(0));
    l.batch_end();
    CHECK_EQ(cap->rows().size(), size_t(1));  // four columns, one line
}

static void test_value_types()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"u", "i", "f", "s", "b", "u8", "neg"});
    g_clock_us = 1;
    l.batch_begin();
    l.column(0, uint64_t(18446744073709551615ULL));
    l.column(1, int64_t(-9));
    l.column(2, csv_logger::fixed{-250, 2});
    l.column(3, std::string("a\"b"));
    l.column(4, true);
    l.column(5, uint8_t(200));
    l.column(6, int(-1));
    l.batch_end();
    CHECK_EQ(cap->rows()[0], "1,18446744073709551615,-9,-2.50,\"a\"\"b\",1,200,-1");
}

static void test_on_change()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b"});
    l.set_mode(csv_logger::on_change);
    auto sample = [&](int a, int b) {
        l.batch_begin();
        l.column(0, a);
        l.column(1, b);
        l.batch_end();
    };
    g_clock_us = 10;
    sample(1, 2);  // the first row always goes out
    g_clock_us = 20;
    sample(1, 2);  // unchanged
    g_clock_us = 30;
    sample(1, 3);  // changed
    g_clock_us = 40;
    sample(1, 3);
    auto rows = cap->rows();
    CHECK_EQ(rows.size(), size_t(2));
    CHECK_EQ(rows[0], "10,1,2");
    CHECK_EQ(rows[1], "30,1,3");
    // A single column() with the same value writes nothing either.
    l.column(1, 3);
    CHECK_EQ(cap->rows().size(), size_t(2));
    l.column(1, 4);
    CHECK_EQ(cap->rows().size(), size_t(3));
}

static void test_every_row_repeats()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a"});
    for (int i = 0; i < 3; ++i)
    {
        l.batch_begin();
        l.column(0, 7);
        l.batch_end();
    }
    CHECK_EQ(cap->rows().size(), size_t(3));
}

static void test_bad_columns_and_batches()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b"});
    l.column(2, 1);  // beyond the header
    CHECK_EQ(l.stats().bad_columns, uint64_t(1));
    CHECK_EQ(cap->rows().size(), size_t(0));
    l.batch_end();  // no batch
    CHECK_EQ(l.stats().stray_batch_ends, uint64_t(1));
    l.batch_begin();
    l.column(0, 5);
    l.batch_begin();  // nested: the first batch is abandoned
    CHECK_EQ(l.stats().unfinished_batches, uint64_t(1));
    l.column(1, 6);
    l.batch_end();
    auto rows = cap->rows();
    CHECK_EQ(rows.size(), size_t(1));
    // The abandoned batch's value 5 is gone; the lock is released (this would hang otherwise).
    CHECK(rows[0].find(",,6") != std::string::npos);
    std::thread other([&] {
        l.batch_begin();
        l.column(0, 1);
        l.batch_end();
    });
    other.join();
    CHECK_EQ(cap->rows().size(), size_t(2));
}

static void test_no_header_grows()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.batch_begin();
    l.column(2, 9);
    l.batch_end();
    CHECK_EQ(cap->rows()[0].substr(cap->rows()[0].find(',')), ",,,9");
    for (const auto& line : cap->lines)
    {
        CHECK(line.first != csv_log::line_kind::header);
    }
}

static void test_threads_one_row_per_batch()
{
    auto cap = std::make_shared<capture>();
    csv_logger l(capture_sink{cap});
    l.set_header({"a", "b"});
    constexpr int per = 500;
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
    {
        ts.emplace_back([&, t] {
            for (int i = 0; i < per; ++i)
            {
                l.batch_begin();
                l.column(0, t);
                l.column(1, t);  // both columns of a row come from the same thread
                l.batch_end();
            }
        });
    }
    for (auto& t : ts)
    {
        t.join();
    }
    auto rows = cap->rows();
    CHECK_EQ(rows.size(), size_t(4 * per));
    for (const auto& r : rows)
    {
        const size_t c1 = r.find(',');
        const size_t c2 = r.find(',', c1 + 1);
        CHECK_EQ(r.substr(c1 + 1, c2 - c1 - 1), r.substr(c2 + 1));  // a == b: no torn rows
    }
}

int main()
{
    csv_logger::set_boot_number(7);
    csv_logger::set_clock(&fake_clock);
    test_batch_and_header();
    test_unbatched_columns_emit_rows();
    test_batch_stages_until_end();
    test_value_types();
    test_on_change();
    test_every_row_repeats();
    test_bad_columns_and_batches();
    test_no_header_grows();
    test_threads_one_row_per_batch();
    TEST_MAIN_END();
}
