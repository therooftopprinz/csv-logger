// Number and string formatting for csv-logger: no printf, no floats, no locale.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace csv_log
{

// Fixed-point value: scaled / 10^decimals, written with exactly `decimals`
// digits after the point (0 decimals = a plain integer).
struct fixed
{
    int64_t scaled = 0;
    unsigned decimals = 0;
};

namespace detail
{

inline void append_u64(std::string& out, uint64_t v)
{
    char buf[20];
    size_t n = 0;
    do
    {
        buf[n++] = char('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
    {
        out.push_back(buf[--n]);
    }
}

inline uint64_t magnitude(int64_t v)
{
    // Safe for INT64_MIN.
    return v < 0 ? uint64_t(0) - uint64_t(v) : uint64_t(v);
}

inline void append_i64(std::string& out, int64_t v)
{
    if (v < 0)
    {
        out.push_back('-');
    }
    append_u64(out, magnitude(v));
}

inline void append_fixed(std::string& out, fixed f)
{
    if (f.decimals == 0)
    {
        append_i64(out, f.scaled);
        return;
    }
    if (f.decimals > 18)
    {
        f.decimals = 18;
    }
    uint64_t scale = 1;
    for (unsigned i = 0; i < f.decimals; ++i)
    {
        scale *= 10;
    }
    const uint64_t mag = magnitude(f.scaled);
    if (f.scaled < 0)
    {
        out.push_back('-');
    }
    append_u64(out, mag / scale);
    out.push_back('.');
    uint64_t frac = mag % scale;
    // Left-pad the fraction with zeros to `decimals` digits.
    std::string digits;
    append_u64(digits, frac);
    for (size_t i = digits.size(); i < f.decimals; ++i)
    {
        out.push_back('0');
    }
    out += digits;
}

// RFC 4180 quoting: a field with a comma, a quote, CR or LF is quoted and
// its quotes doubled. CR and LF are written as a space: one row is one line
// (and one datagram), whatever the text holds.
inline void append_text(std::string& out, std::string_view s)
{
    bool quote = false;
    for (char c : s)
    {
        if (c == ',' || c == '"' || c == '\r' || c == '\n')
        {
            quote = true;
            break;
        }
    }
    if (!quote)
    {
        out.append(s.data(), s.size());
        return;
    }
    out.push_back('"');
    for (char c : s)
    {
        if (c == '"')
        {
            out += "\"\"";
        }
        else if (c == '\r' || c == '\n')
        {
            out.push_back(' ');
        }
        else
        {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

}  // namespace detail
}  // namespace csv_log
