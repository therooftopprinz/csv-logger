#include "csv_logger/format.hpp"

#include <iostream>
#include <limits>

#include "test_util.hpp"

using namespace csv_log::detail;

static std::string u(uint64_t v)
{
    std::string s;
    append_u64(s, v);
    return s;
}
static std::string i(int64_t v)
{
    std::string s;
    append_i64(s, v);
    return s;
}
static std::string f(int64_t scaled, unsigned d)
{
    std::string s;
    append_fixed(s, csv_log::fixed{scaled, d});
    return s;
}
static std::string t(std::string_view v)
{
    std::string s;
    append_text(s, v);
    return s;
}

int main()
{
    CHECK_EQ(u(0), "0");
    CHECK_EQ(u(9), "9");
    CHECK_EQ(u(10), "10");
    CHECK_EQ(u(18446744073709551615ULL), "18446744073709551615");
    CHECK_EQ(i(0), "0");
    CHECK_EQ(i(-1), "-1");
    CHECK_EQ(i(std::numeric_limits<int64_t>::max()), "9223372036854775807");
    CHECK_EQ(i(std::numeric_limits<int64_t>::min()), "-9223372036854775808");
    CHECK_EQ(f(2930, 2), "29.30");
    CHECK_EQ(f(-2930, 2), "-29.30");
    CHECK_EQ(f(5, 2), "0.05");
    CHECK_EQ(f(-5, 3), "-0.005");
    CHECK_EQ(f(0, 3), "0.000");
    CHECK_EQ(f(7, 0), "7");
    CHECK_EQ(f(-7, 0), "-7");
    CHECK_EQ(f(123456, 3), "123.456");
    CHECK_EQ(f(std::numeric_limits<int64_t>::min(), 1), "-922337203685477580.8");
    CHECK_EQ(t("plain text"), "plain text");
    CHECK_EQ(t(""), "");
    CHECK_EQ(t("a,b"), "\"a,b\"");
    CHECK_EQ(t("say \"hi\""), "\"say \"\"hi\"\"\"");
    CHECK_EQ(t("two\nlines\r\nhere"), "\"two lines  here\"");
    TEST_MAIN_END();
}
