// Golden files for the Android receiver (csv-logger/android): the same
// scenario goes through file_helper (the expected files) and through
// datagram_helper (the datagrams a phone receives). The Java CsvLogger must
// turn tests/golden/datagrams.txt into tests/golden/expected/*.
//
//   golden_gen <dir> write   regenerate the files
//   golden_gen <dir> check   compare (the ctest "golden" test)
#include "csv_logger/datagram_helper.hpp"
#include "csv_logger/file_helper.hpp"

#include <fstream>
#include <sstream>

#include "test_util.hpp"

namespace
{
constexpr uint32_t k_boot = 9;
constexpr size_t k_a_max_line = 3;  // the Java test uses the same limits
constexpr size_t k_b_max_line = 2;

struct scenario_result
{
    std::map<std::string, std::string> files;
    std::vector<std::string> datagrams;
};

template <class Logger>
void run_scenario(Logger& a, Logger& b, bool datagram)
{
    a.set_header({"x", "label"});
    a.set_max_line(k_a_max_line);
    b.set_header({"mode"});
    b.set_mode(csv_logger::on_change);
    b.set_max_line(k_b_max_line);
    if (datagram)
    {
        g_clock_us = 50;
        csv_logger::maintain();  // headers
    }
    for (int i = 0; i < 6; ++i)
    {
        g_clock_us = 100 + i * 10;
        a.batch_begin();
        a.column(0, i * 7);
        a.column(1, i == 2 ? "a,b" : "plain");
        a.batch_end();
        g_clock_us = 100 + i * 10 + 5;
        b.batch_begin();
        b.column(0, i < 2 ? "A" : i < 4 ? "B" : "C");
        b.batch_end();
    }
    if (datagram)
    {
        g_clock_us = 20000000;
        csv_logger::maintain();  // snapshot of the on_change logger
    }
}

scenario_result generate()
{
    csv_logger::set_boot_number(k_boot);
    csv_logger::set_clock(&fake_clock);
    scenario_result r;
    {
        auto be = std::make_shared<mem_backend>();
        csv_logger a(file_helper("/g", "stream_a", be));
        csv_logger b(file_helper("/g", "stream_b", be));
        run_scenario(a, b, false);
        r.files = be->files;
    }
    {
        auto cap = std::make_shared<std::vector<std::string>>();
        auto send = [cap](const uint8_t* d, size_t n) {
            cap->emplace_back(reinterpret_cast<const char*>(d), n);
            return true;
        };
        csv_logger a(datagram_helper("rov", "stream_a", send, 1438));
        csv_logger b(datagram_helper("rov", "stream_b", send, 1438));
        run_scenario(a, b, true);
        r.datagrams = *cap;
    }
    return r;
}

std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
}  // namespace

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: golden_gen <dir> write|check\n");
        return 2;
    }
    const std::string dir = argv[1];
    const bool write = std::string(argv[2]) == "write";
    const scenario_result r = generate();
    std::string dg;
    for (const auto& d : r.datagrams)
    {
        dg += d + "\n";
    }
    if (write)
    {
        std::system(("mkdir -p " + dir + "/expected").c_str());
        std::ofstream(dir + "/datagrams.txt", std::ios::binary) << dg;
        for (const auto& f : r.files)
        {
            std::ofstream(dir + "/expected/" + f.first.substr(f.first.rfind('/') + 1), std::ios::binary) << f.second;
        }
        return 0;
    }
    CHECK_EQ(slurp(dir + "/datagrams.txt"), dg);
    for (const auto& f : r.files)
    {
        CHECK_EQ(slurp(dir + "/expected/" + f.first.substr(f.first.rfind('/') + 1)), f.second);
    }
    TEST_MAIN_END();
}
