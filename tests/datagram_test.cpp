// Datagram sink: framing, drops, MTU, header and snapshot resends.
#include "csv_logger/datagram_helper.hpp"

#include "test_util.hpp"

struct wire
{
    std::vector<std::string> sent;
    bool ready = true;
    bool send(const uint8_t* d, size_t n)
    {
        if (!ready)
        {
            return false;
        }
        sent.emplace_back(reinterpret_cast<const char*>(d), n);
        return true;
    }
};

static datagram_helper make(wire& w, size_t mtu = 1438)
{
    return datagram_helper("rov", "c6_tx", [&w](const uint8_t* d, size_t n) { return w.send(d, n); }, mtu,
                           [&w] { return w.ready; });
}

static void test_framing()
{
    wire w;
    csv_logger::set_boot_number(5102);
    csv_logger l(make(w));
    l.set_header({"ether_pkt", "air_pkt"});
    g_clock_us = 1234;
    l.batch_begin();
    l.column(0, 10);
    l.column(1, 20);
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(1));
    CHECK_EQ(w.sent[0], "rov.c6_tx.5102 D 1234,10,20");
    csv_logger::maintain();  // no peer-ready edge yet: the header goes out
    CHECK_EQ(w.sent.size() >= 2, true);
    CHECK_EQ(w.sent.back(), "rov.c6_tx.5102 H boot_us,ether_pkt,air_pkt");
}

static void test_drop_when_peer_not_ready()
{
    wire w;
    w.ready = false;
    csv_logger::set_boot_number(1);
    csv_logger l(make(w));
    l.set_header({"a"});
    l.batch_begin();
    l.column(0, 1);
    l.batch_end();
    l.batch_begin();
    l.column(0, 2);
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(0));
    CHECK_EQ(l.stats().dropped_lines, uint64_t(2));  // dropped, not buffered
    CHECK(!l.stats().peer_ready);
    CHECK_EQ(l.stats().connects, uint64_t(0));
    w.ready = true;
    l.batch_begin();
    l.column(0, 3);
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(1));  // only the new one: nothing was queued
    CHECK(l.stats().peer_ready);
    CHECK_EQ(l.stats().connects, uint64_t(1));
}

static void test_oversize_not_truncated()
{
    wire w;
    csv_logger::set_boot_number(1);
    csv_logger l(make(w, 40));
    l.set_header({"s"});
    l.batch_begin();
    l.column(0, std::string(100, 'x'));
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(0));
    CHECK_EQ(l.stats().oversize_lines, uint64_t(1));
    l.batch_begin();
    l.column(0, "short");
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(1));
    CHECK_EQ(w.sent[0].size() <= 40, true);
    CHECK(w.sent[0].find("short") != std::string::npos);
}

static void test_exact_mtu_fits()
{
    wire w;
    csv_logger::set_boot_number(1);
    // "rov.c6_tx.1 D " = 14 bytes, then "<time>,<value>".
    g_clock_us = 1;
    csv_logger l(make(w, 14 + 2 + 3));
    l.set_header({"s"});
    l.batch_begin();
    l.column(0, "abc");
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(1));
    CHECK_EQ(w.sent[0], "rov.c6_tx.1 D 1,abc");
    l.batch_begin();
    l.column(0, "abcd");
    l.batch_end();
    CHECK_EQ(w.sent.size(), size_t(1));
    CHECK_EQ(l.stats().oversize_lines, uint64_t(1));
}

static void test_resends()
{
    wire w;
    csv_logger::set_boot_number(2);
    csv_logger l(make(w));
    l.set_header({"a"});
    l.set_mode(csv_logger::on_change);
    g_clock_us = 1000000;
    l.batch_begin();
    l.column(0, 1);
    l.batch_end();  // sent: D
    w.sent.clear();
    // The first maintain: the header and the snapshot.
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(2));
    CHECK_EQ(w.sent[0], "rov.c6_tx.2 C boot_us,a");  // C: the header of an on_change logger
    CHECK_EQ(w.sent[1], "rov.c6_tx.2 S 1000000,1");
    w.sent.clear();
    g_clock_us += 5000000;  // 5 s: nothing due
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(0));
    g_clock_us += 5000000;  // 10 s since the snapshot: the snapshot only
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(1));
    CHECK_EQ(w.sent[0], "rov.c6_tx.2 S 1000000,1");
    w.sent.clear();
    g_clock_us += 50000000;  // 60 s since the header: both
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(2));
    CHECK_EQ(w.sent[0].substr(0, 16), "rov.c6_tx.2 C bo");
    w.sent.clear();
    // The peer goes away and comes back: header and snapshot at once.
    w.ready = false;
    g_clock_us += 2000000;
    csv_logger::maintain();
    CHECK(!l.stats().peer_ready);
    w.ready = true;
    g_clock_us += 2000000;
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(2));
    CHECK_EQ(w.sent[0].substr(0, 16), "rov.c6_tx.2 C bo");
    CHECK_EQ(w.sent[1], "rov.c6_tx.2 S 1000000,1");
}

static void test_every_row_has_no_snapshot()
{
    wire w;
    csv_logger::set_boot_number(2);
    csv_logger l(make(w));
    l.set_header({"a"});
    l.batch_begin();
    l.column(0, 1);
    l.batch_end();
    w.sent.clear();
    csv_logger::maintain();
    CHECK_EQ(w.sent.size(), size_t(1));  // the header only
}

// A peer that comes back is sent rows before the next maintain(); the header
// (and the snapshot) must still go out at that maintain(), not up to 60 s later.
static void test_reconnect_with_rows_before_maintain(csv_logger::mode_t mode)
{
    wire w;
    csv_logger::set_boot_number(4);
    csv_logger l(make(w));
    l.set_header({"a"});
    l.set_mode(mode);
    auto tick = [&](int v)
    {
        g_clock_us += 2000000;
        l.batch_begin();
        l.column(0, v);
        l.batch_end();
        csv_logger::maintain();
    };
    tick(1);
    tick(2);
    w.ready = false;
    tick(3);
    w.ready = true;
    w.sent.clear();
    tick(4);
    const bool change = mode == csv_logger::on_change;
    CHECK_EQ(w.sent.size(), size_t(change ? 3 : 2));
    CHECK_EQ(w.sent[0].substr(0, 14), "rov.c6_tx.4 D ");
    CHECK_EQ(w.sent[1], std::string("rov.c6_tx.4 ") + (change ? "C" : "H") + " boot_us,a");
    if (change)
    {
        CHECK_EQ(w.sent[2].substr(0, 14), "rov.c6_tx.4 S ");
    }
    w.sent.clear();
    tick(5);  // once only
    CHECK_EQ(w.sent.size(), size_t(1));
}

static void test_name_cleaned()
{
    wire w;
    csv_logger::set_boot_number(3);
    csv_logger l(datagram_helper("r.o v", "a b.c", [&w](const uint8_t* d, size_t n) { return w.send(d, n); }, 100));
    l.column(0, 1);
    CHECK_EQ(w.sent[0].substr(0, 16), "r_o_v.a_b_c.3 D ");
}

int main()
{
    csv_logger::set_clock(&fake_clock);
    test_framing();
    test_drop_when_peer_not_ready();
    test_oversize_not_truncated();
    test_exact_mtu_fits();
    test_resends();
    test_every_row_has_no_snapshot();
    test_reconnect_with_rows_before_maintain(csv_logger::every_row);
    test_reconnect_with_rows_before_maintain(csv_logger::on_change);
    test_name_cleaned();
    TEST_MAIN_END();
}
