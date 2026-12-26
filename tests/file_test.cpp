// File sink: naming, rotation, repeat-on-rotate, fault injection.
#include "csv_logger/file_helper.hpp"

#include "test_util.hpp"

static std::shared_ptr<mem_backend> backend()
{
    return std::make_shared<mem_backend>();
}

static void test_numbering_and_header()
{
    auto b = backend();
    csv_logger::set_boot_number(5102);
    {
        csv_logger l(file_helper("/log", "c6_tx", b));
        l.set_header({"a", "b"});
        g_clock_us = 10;
        l.batch_begin();
        l.column(0, 1);
        l.column(1, 2);
        l.batch_end();
    }
    CHECK_EQ(b->files.size(), size_t(1));
    CHECK_EQ(b->files.begin()->first, "/log/c6_tx.5102.log.000");
    CHECK_EQ(b->files.begin()->second, "boot_us,a,b\n10,1,2\n");
    // A second logger of the same name (same boot) takes the first unused number.
    {
        csv_logger l(file_helper("/log", "c6_tx", b));
        l.set_header({"a"});
        l.column(0, 5);
    }
    CHECK_EQ(b->files.count("/log/c6_tx.5102.log.001"), size_t(1));
    // Another boot starts again at 000.
    csv_logger::set_boot_number(5103);
    {
        csv_logger l(file_helper("/log", "c6_tx", b));
        l.column(0, 1);
    }
    CHECK_EQ(b->files.count("/log/c6_tx.5103.log.000"), size_t(1));
    csv_logger::set_boot_number(5102);
}

static void test_rotation_by_lines()
{
    auto b = backend();
    csv_logger l(file_helper("/log", "x", b));
    l.set_header({"v"});
    l.set_max_line(3);
    for (int i = 0; i < 7; ++i)
    {
        g_clock_us = 100 + i;
        l.batch_begin();
        l.column(0, i);
        l.batch_end();
    }
    CHECK_EQ(b->files.size(), size_t(3));
    // 3 rows per file, each starting with the header; every_row does not repeat.
    CHECK_EQ(b->files["/log/x.5102.log.000"], "boot_us,v\n100,0\n101,1\n102,2\n");
    CHECK_EQ(b->files["/log/x.5102.log.001"], "boot_us,v\n103,3\n104,4\n105,5\n");
    CHECK_EQ(b->files["/log/x.5102.log.002"], "boot_us,v\n106,6\n");
    CHECK_EQ(l.stats().rotations, uint64_t(2));
}

static void test_rotation_by_size()
{
    auto b = backend();
    csv_logger l(file_helper("/log", "y", b));
    l.set_header({"v"});
    l.set_max_size(40);
    for (int i = 0; i < 10; ++i)
    {
        g_clock_us = 1000 + i;
        l.batch_begin();
        l.column(0, i);
        l.batch_end();
    }
    CHECK(b->files.size() > 1);
    for (const auto& f : b->files)
    {
        CHECK(f.second.size() <= 40);
        CHECK_EQ(f.second.substr(0, 10), "boot_us,v\n");
    }
    // Nothing lost or duplicated: all ten rows, in order.
    std::string all;
    for (const auto& f : b->files)
    {
        for (const auto& line : split_lines(f.second))
        {
            if (line != "boot_us,v")
            {
                all += line + ";";
            }
        }
    }
    CHECK_EQ(all, "1000,0;1001,1;1002,2;1003,3;1004,4;1005,5;1006,6;1007,7;1008,8;1009,9;");
}

static void test_on_change_repeats_last_row_on_rotate()
{
    auto b = backend();
    csv_logger l(file_helper("/log", "cfg", b));
    l.set_header({"mod"});
    l.set_mode(csv_logger::on_change);
    l.set_max_line(2);
    auto set = [&](int t, const char* v) {
        g_clock_us = t;
        l.batch_begin();
        l.column(0, v);
        l.batch_end();
    };
    set(1, "A");
    set(2, "B");
    set(3, "B");  // unchanged: no row
    set(4, "C");  // the file is full (2 rows): rotate, header, the last row (B), then C
    CHECK_EQ(b->files["/log/cfg.5102.log.000"], "boot_us,mod\n1,A\n2,B\n");
    CHECK_EQ(b->files["/log/cfg.5102.log.001"], "boot_us,mod\n2,B\n4,C\n");
}

static void test_limit_smaller_than_a_row_does_not_loop()
{
    auto b = backend();
    csv_logger l(file_helper("/log", "z", b));
    l.set_header({"v"});
    l.set_max_size(1);
    l.set_max_line(1);
    for (int i = 0; i < 3; ++i)
    {
        l.column(0, i);
    }
    CHECK_EQ(b->files.size(), size_t(3));  // one row per file, no endless rotation
    CHECK_EQ(l.stats().rows, uint64_t(3));
}

static void test_full_disk()
{
    auto b = backend();
    b->capacity = 30;
    csv_logger l(file_helper("/log", "d", b));
    l.set_header({"v"});
    for (int i = 0; i < 5; ++i)
    {
        g_clock_us = 100 + i;
        l.column(0, i);
    }
    CHECK(l.stats().write_errors > 0);
    CHECK(l.stats().dropped_lines > 0);
    // Whatever is on disk is whole lines plus at most one partial (the one cut by the full disk).
    for (const auto& f : b->files)
    {
        CHECK(f.second.empty() || f.second[0] == 'b');
    }
    // Space comes back: logging resumes in a new file after the retry period.
    b->capacity = -1;
    g_clock_us += file_helper::retry_period_us + 1;
    const uint64_t rows_before = l.stats().rows;
    l.column(0, 99);
    CHECK_EQ(l.stats().rows, rows_before + 1);
    bool found = false;
    for (const auto& f : b->files)
    {
        if (f.second.find(",99\n") != std::string::npos)
        {
            found = true;
            CHECK_EQ(f.second.substr(0, 10), "boot_us,v\n");  // a new file starts with the header
        }
    }
    CHECK(found);
}

static void test_short_writes_are_completed()
{
    auto b = backend();
    b->max_chunk = 3;
    csv_logger l(file_helper("/log", "s", b));
    l.set_header({"v"});
    g_clock_us = 55;
    l.column(0, 1234567);
    CHECK_EQ(b->files["/log/s.5102.log.000"], "boot_us,v\n55,1234567\n");
    CHECK_EQ(l.stats().write_errors, uint64_t(0));
}

static void test_eio_closes_file_and_next_line_starts_a_new_one()
{
    auto b = backend();
    csv_logger l(file_helper("/log", "e", b));
    l.set_header({"v"});
    g_clock_us = 1;
    l.column(0, 1);  // writes 1 (header) + 2 (row)
    b->fail_write_at = b->writes + 1;
    g_clock_us = 2;
    l.column(0, 2);  // EIO on this write
    CHECK_EQ(l.stats().write_errors, uint64_t(1));
    g_clock_us = 3;
    l.column(0, 3);
    CHECK_EQ(b->files.size(), size_t(2));
    CHECK_EQ(b->files["/log/e.5102.log.000"], "boot_us,v\n1,1\n");
    CHECK_EQ(b->files["/log/e.5102.log.001"], "boot_us,v\n3,3\n");
}

static void test_power_cut_mid_line()
{
    auto b = backend();
    {
        csv_logger l(file_helper("/log", "p", b));
        l.set_header({"v"});
        g_clock_us = 1;
        l.column(0, 1);
        b->cut_after = b->total + 5;  // the next line is cut after 5 bytes
        g_clock_us = 2;
        l.column(0, 22222);
        l.column(0, 3);  // after the cut nothing works
    }
    const std::string& f = b->files["/log/p.5102.log.000"];
    auto lines = split_lines(f);
    CHECK_EQ(lines[0], "boot_us,v");
    CHECK_EQ(lines[1], "1,1");
    CHECK(f.back() != '\n');  // the cut line is partial: a reader drops a last line without newline
    // The restart: a new logger instance (same boot number in this test) never appends to the old file.
    b->dead = false;
    b->cut_after = -1;
    {
        csv_logger l(file_helper("/log", "p", b));
        l.set_header({"v"});
        g_clock_us = 9;
        l.column(0, 9);
    }
    CHECK_EQ(b->files["/log/p.5102.log.001"], "boot_us,v\n9,9\n");
}

static void test_open_failure_retries()
{
    auto b = backend();
    b->fail_create = 1;
    csv_logger l(file_helper("/log", "o", b));
    l.set_header({"v"});
    g_clock_us = 10;
    l.column(0, 1);  // create fails
    CHECK_EQ(l.stats().rows, uint64_t(0));
    g_clock_us = 11;
    l.column(0, 2);  // within the retry period: not even tried
    CHECK_EQ(b->files.size(), size_t(0));
    g_clock_us = 10 + file_helper::retry_period_us + 1;
    l.column(0, 3);
    CHECK_EQ(l.stats().rows, uint64_t(1));
}

static void test_widens_past_999()
{
    auto b = backend();
    for (int i = 0; i < 1001; ++i)
    {
        b->files["/log/w.5102.log." + std::string(i < 10 ? "00" : i < 100 ? "0" : "") + std::to_string(i)] = "";
    }
    csv_logger l(file_helper("/log", "w", b));
    l.column(0, 1);
    CHECK_EQ(b->files.count("/log/w.5102.log.1001"), size_t(1));
}

static void test_posix_backend()
{
    char tmpl[] = "/tmp/csvlog_test_XXXXXX";
    const char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (!dir)
    {
        return;
    }
    const std::string path = std::string(dir) + "/sub/dir";
    {
        csv_logger l(file_helper(path, "t"));
        l.set_header({"v"});
        g_clock_us = 4;
        l.column(0, 8);
    }
    std::FILE* f = std::fopen((path + "/t.5102.log.000").c_str(), "r");
    CHECK(f != nullptr);
    if (f)
    {
        char buf[64] = {};
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        std::fclose(f);
        CHECK_EQ(std::string(buf, n), "boot_us,v\n4,8\n");
    }
    std::string cmd = std::string("rm -rf ") + dir;
    CHECK_EQ(std::system(cmd.c_str()), 0);
}

int main()
{
    csv_logger::set_boot_number(5102);
    csv_logger::set_clock(&fake_clock);
    test_numbering_and_header();
    test_rotation_by_lines();
    test_rotation_by_size();
    test_on_change_repeats_last_row_on_rotate();
    test_limit_smaller_than_a_row_does_not_loop();
    test_full_disk();
    test_short_writes_are_completed();
    test_eio_closes_file_and_next_line_starts_a_new_one();
    test_power_cut_mid_line();
    test_open_failure_retries();
    test_widens_past_999();
    test_posix_backend();
    TEST_MAIN_END();
}
