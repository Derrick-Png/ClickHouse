/// Ported from VictoriaMetrics `lib/timeutil` and `lib/httputil` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster with the time parsing fixes #11278 and #11335, and the layouts of Go's `time.Parse` they use
/// (BSD-3-Clause), Go 1.26; Go's license is in `src/Parsers/MetricsQL/GoCompat/LICENSE`.

#include <Storages/TimeSeries/MetricsQL/TimeParsing.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/Lexer.h>

#include <limits>
#include <vector>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
}

namespace MetricsQL
{

namespace
{

constexpr Int64 MIN_INT64 = std::numeric_limits<Int64>::min();
constexpr Int64 MAX_INT64 = std::numeric_limits<Int64>::max();

/// A value or the text of the Go error.
struct Parsed
{
    Int64 value = 0;
    String error;

    bool ok() const { return error.empty(); }
};

Parsed fail(String error)
{
    return Parsed{0, std::move(error)};
}


/// ---- Go's `time.Parse`, for the layouts `ParseTimeAt` uses ----

/// The `std` chunks of the layouts (`stdLongYear`, `stdZeroMonth`, ... in Go's `time/format.go`).
enum class Std : UInt8
{
    End,
    LongYear,
    ZeroMonth,
    ZeroDay,
    Hour,
    ZeroMinute,
    ZeroSecond,
    ISO8601ColonTZ,
};

struct Chunk
{
    std::string_view prefix;
    Std std;
    std::string_view std_str;
};

struct Layout
{
    std::string_view text;
    std::vector<Chunk> chunks;
};

const Layout & layoutYear()
{
    static const Layout layout{"2006", {{"", Std::LongYear, "2006"}, {"", Std::End, ""}}};
    return layout;
}

/// `2006-01`, `2006-01-02`, ..., `2006-01-02T15:04:05`, and RFC3339 `2006-01-02T15:04:05Z07:00`: prefixes of one chunk list.
const Layout & layoutDate(size_t num_chunks, std::string_view text)
{
    static const std::vector<Chunk> all = {
        {"", Std::LongYear, "2006"},
        {"-", Std::ZeroMonth, "01"},
        {"-", Std::ZeroDay, "02"},
        {"T", Std::Hour, "15"},
        {":", Std::ZeroMinute, "04"},
        {":", Std::ZeroSecond, "05"},
        {"", Std::ISO8601ColonTZ, "Z07:00"},
    };
    static const std::vector<Layout> layouts = []
    {
        std::vector<Layout> res;
        const std::string_view texts[] = {"2006-01", "2006-01-02", "2006-01-02T15", "2006-01-02T15:04", "2006-01-02T15:04:05", "2006-01-02T15:04:05Z07:00"};
        for (size_t n = 2; n <= all.size(); ++n)
        {
            Layout layout{texts[n - 2], std::vector<Chunk>(all.begin(), all.begin() + n)};
            layout.chunks.push_back({"", Std::End, ""});
            res.push_back(std::move(layout));
        }
        return res;
    }();
    const Layout & res = layouts.at(num_chunks - 2);
    chassert(res.text == text);
    return res;
}

/// `quote` from Go's `time` package: `\xNN` for non-ASCII and control bytes, `\` before `"` and `\`.
String timeQuote(std::string_view s)
{
    static constexpr char lowerhex[] = "0123456789abcdef";
    String res = "\"";
    size_t i = 0;
    while (i < s.size())
    {
        auto [c, width] = GoCompat::decodeRune(s.substr(i));
        if (c >= 0x80 || c < ' ')
        {
            for (size_t j = 0; j < width; ++j)
            {
                auto b = static_cast<UInt8>(s[i + j]);
                res += "\\x";
                res += lowerhex[b >> 4];
                res += lowerhex[b & 0xF];
            }
        }
        else
        {
            if (c == '"' || c == '\\')
                res += '\\';
            res += static_cast<char>(c);
        }
        i += width;
    }
    res += '"';
    return res;
}

/// `newParseError(...).Error()`
String parseError(std::string_view layout, std::string_view value, std::string_view layout_elem, std::string_view value_elem, std::string_view message)
{
    if (message.empty())
        return "parsing time " + timeQuote(value) + " as " + timeQuote(layout) + ": cannot parse " + timeQuote(value_elem) + " as "
            + timeQuote(layout_elem);
    return "parsing time " + timeQuote(value) + String{message};
}

bool isDigit(std::string_view s, size_t i)
{
    return i < s.size() && s[i] >= '0' && s[i] <= '9';
}

/// `getnum`: one or two digits (`fixed` requires two). Returns false on `errBad`, leaving `s` as is.
bool getnum(std::string_view & s, bool fixed, int & res)
{
    if (!isDigit(s, 0))
        return false;
    if (!isDigit(s, 1))
    {
        if (fixed)
            return false;
        res = s[0] - '0';
        s.remove_prefix(1);
        return true;
    }
    res = (s[0] - '0') * 10 + (s[1] - '0');
    s.remove_prefix(2);
    return true;
}

/// `atoi` from Go's `time` package: an optional sign and digits, nothing else.
bool timeAtoi(std::string_view s, int & res)
{
    bool neg = false;
    if (!s.empty() && (s[0] == '-' || s[0] == '+'))
    {
        neg = s[0] == '-';
        s.remove_prefix(1);
    }
    UInt64 x = 0;
    size_t i = 0;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i)
    {
        if (x > (UInt64{1} << 63) / 10)
            return false;
        x = x * 10 + static_cast<UInt64>(s[i] - '0');
        if (x > (UInt64{1} << 63))
            return false;
    }
    if (i != s.size())
        return false;
    res = static_cast<int>(static_cast<Int64>(x));
    if (neg)
        res = -res;
    return true;
}

bool isLeap(Int64 year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

int daysIn(int month, Int64 year)
{
    static constexpr int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && isLeap(year))
        return 29;
    return days[month - 1];
}

/// Days since 1970-01-01 of a proleptic Gregorian date.
Int64 daysFromCivil(Int64 y, Int64 m, Int64 d)
{
    y -= m <= 2;
    const Int64 era = (y >= 0 ? y : y - 399) / 400;
    const Int64 yoe = y - era * 400;
    const Int64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const Int64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/// `time.Parse(layout, value).UnixNano()`: the layout has no zone except RFC3339's, so the default zone is UTC.
/// As in Go, `UnixNano` wraps around for times outside the years 1678..2262.
Parsed goTimeParse(const Layout & layout, std::string_view value)
{
    const std::string_view avalue = value;
    int year = 0;
    int month = -1;
    int day = -1;
    int hour = 0;
    int min = 0;
    int sec = 0;
    int nsec = 0;
    int zone_offset = -1;

    for (const auto & chunk : layout.chunks)
    {
        for (char c : chunk.prefix)
        {
            if (value.empty() || value[0] != c)
                return fail(parseError(layout.text, avalue, chunk.prefix, value, ""));
            value.remove_prefix(1);
        }
        if (chunk.std == Std::End)
        {
            if (!value.empty())
                return fail(parseError(layout.text, avalue, "", value, ": extra text: " + timeQuote(value)));
            break;
        }

        const std::string_view hold = value;
        bool err = false;
        std::string_view range_err;
        switch (chunk.std)
        {
            case Std::LongYear:
                if (value.size() < 4 || !isDigit(value, 0))
                {
                    err = true;
                    break;
                }
                err = !timeAtoi(value.substr(0, 4), year);
                value.remove_prefix(4);
                break;
            case Std::ZeroMonth:
                err = !getnum(value, true, month);
                if (!err && (month <= 0 || 12 < month))
                    range_err = "month";
                break;
            case Std::ZeroDay:
                err = !getnum(value, true, day);
                break;
            case Std::Hour:
                err = !getnum(value, false, hour);
                if (hour < 0 || 24 <= hour)
                    range_err = "hour";
                break;
            case Std::ZeroMinute:
                err = !getnum(value, true, min);
                if (min < 0 || 60 <= min)
                    range_err = "minute";
                break;
            case Std::ZeroSecond:
                err = !getnum(value, true, sec);
                if (err)
                    break;
                if (sec < 0 || 60 <= sec)
                {
                    range_err = "second";
                    break;
                }
                /// A fractional second in the input, which none of these layouts has: `parseNanoseconds`.
                if (value.size() >= 2 && (value[0] == '.' || value[0] == ',') && isDigit(value, 1))
                {
                    size_t n = 2;
                    while (n < value.size() && isDigit(value, n))
                        ++n;
                    size_t nbytes = std::min<size_t>(n, 10);
                    err = !timeAtoi(value.substr(1, nbytes - 1), nsec);
                    for (size_t i = 0; !err && i < 10 - nbytes; ++i)
                        nsec *= 10;
                    value.remove_prefix(n);
                }
                break;
            case Std::ISO8601ColonTZ:
            {
                if (!value.empty() && value[0] == 'Z')
                {
                    value.remove_prefix(1);
                    zone_offset = 0;
                    break;
                }
                if (value.size() < 6 || value[3] != ':')
                {
                    err = true;
                    break;
                }
                char sign = value[0];
                std::string_view hour_str = value.substr(1, 2);
                std::string_view min_str = value.substr(4, 2);
                value.remove_prefix(6);
                int hr = 0;
                int mm = 0;
                err = !getnum(hour_str, true, hr) || !getnum(min_str, true, mm);
                if (hr > 24)
                    range_err = "time zone offset hour";
                if (mm > 60)
                    range_err = "time zone offset minute";
                zone_offset = (hr * 60 + mm) * 60;
                if (sign == '-')
                    zone_offset = -zone_offset;
                else if (sign != '+')
                    err = true;
                break;
            }
            case Std::End:
                break;
        }
        if (!range_err.empty())
            return fail(parseError(layout.text, avalue, chunk.std_str, value, ": " + String{range_err} + " out of range"));
        if (err)
            return fail(parseError(layout.text, avalue, chunk.std_str, hold, ""));
    }

    if (month < 0)
        month = 1;
    if (day < 0)
        day = 1;
    if (day < 1 || day > daysIn(month, year))
        return fail(parseError(layout.text, avalue, "", value, ": day out of range"));

    Int64 unix_sec = daysFromCivil(year, month, day) * 86400 + hour * 3600 + min * 60 + sec;
    if (zone_offset != -1)
        unix_sec -= zone_offset;
    return Parsed{static_cast<Int64>(static_cast<UInt64>(unix_sec) * 1'000'000'000ULL + static_cast<UInt64>(nsec)), {}};
}


/// ---- `lib/timeutil` ----

Int64 subInt64NoOverflow(Int64 a, Int64 b)
{
    if (b >= 0)
    {
        if (a < MIN_INT64 + b)
            return MIN_INT64;
        return a - b;
    }
    if (a > MAX_INT64 + b)
        return MAX_INT64;
    return a - b;
}

/// `parseTimeAt` from `lib/timeutil/time.go`.
Parsed parseTimeLayout(const Layout & layout, std::string_view value, Int64 tz_offset_nsec)
{
    Parsed t = goTimeParse(layout, value);
    if (!t.ok())
        return t;
    return Parsed{subInt64NoOverflow(t.value, -tz_offset_nsec), {}};
}

std::optional<Int64> tryParseInt64(std::string_view s)
{
    auto res = GoCompat::parseInt(s, 10);
    if (res.error != GoCompat::StrconvError::None)
        return std::nullopt;
    return res.value;
}

constexpr Int64 decimal_multipliers[] = {
    0, 10, 100, 1'000, 10'000, 100'000, 1'000'000, 10'000'000, 100'000'000, 1'000'000'000, 10'000'000'000, 100'000'000'000,
    1'000'000'000'000, 10'000'000'000'000, 100'000'000'000'000, 1'000'000'000'000'000, 10'000'000'000'000'000,
    100'000'000'000'000'000, 1'000'000'000'000'000'000};
constexpr Int64 num_decimal_multipliers = std::size(decimal_multipliers);

constexpr Int64 MAX_VALID_SECOND = MAX_INT64 / 1'000'000'000;
constexpr Int64 MAX_VALID_MILLI = MAX_INT64 / 1'000'000;
constexpr Int64 MAX_VALID_MICRO = MAX_INT64 / 1'000;
constexpr Int64 MIN_VALID_SECOND = MIN_INT64 / 1'000'000'000;
constexpr Int64 MIN_VALID_MILLI = MIN_INT64 / 1'000'000;
constexpr Int64 MIN_VALID_MICRO = MIN_INT64 / 1'000;

/// `getUnixTimestampMultiplier`: the multiplier to nanoseconds and the number of fractional digits of the unit of `n`.
std::pair<Int64, size_t> getUnixTimestampMultiplier(Int64 n)
{
    if (n <= MAX_VALID_SECOND && n >= MIN_VALID_SECOND)
        return {1'000'000'000, 9};
    if (n <= MAX_VALID_MILLI && n >= MIN_VALID_MILLI)
        return {1'000'000, 6};
    if (n <= MAX_VALID_MICRO && n >= MIN_VALID_MICRO)
        return {1'000, 3};
    return {1, 0};
}

Int64 getUnixTimestampNanoseconds(Int64 n)
{
    return n * getUnixTimestampMultiplier(n).first;
}

std::optional<Int64> multiplyByDecimalExp(Int64 n, Int64 decimal_exp)
{
    if (decimal_exp < 0 || decimal_exp >= num_decimal_multipliers)
        return std::nullopt;
    if (decimal_exp == 0)
        return n;
    Int64 m = decimal_multipliers[decimal_exp];
    if ((n >= 0 && n > MAX_INT64 / m) || (n < 0 && n < MIN_INT64 / m))
        return std::nullopt;
    return n * m;
}

std::optional<Int64> tryParseDecimalMantissaAsInt(std::string_view int_str, std::string_view frac_str)
{
    auto n = tryParseInt64(int_str);
    if (!n)
        return std::nullopt;
    auto num = multiplyByDecimalExp(*n, static_cast<Int64>(frac_str.size()));
    if (!num)
        return std::nullopt;
    auto frac = tryParseInt64(frac_str);
    if (!frac)
        return std::nullopt;
    if (*num >= 0)
    {
        if (*num > MAX_INT64 - *frac)
            return std::nullopt;
        return *num + *frac;
    }
    if (*num < MIN_INT64 + *frac)
        return std::nullopt;
    return *num - *frac;
}

std::optional<Int64> tryParseFractionalUnixTimestamp(std::string_view int_str, std::string_view frac_str)
{
    auto parsed = tryParseInt64(int_str);
    if (!parsed)
        return std::nullopt;
    Int64 n = *parsed;
    bool is_negative = n < 0 || (n == 0 && int_str.starts_with('-'));

    auto [multiplier, max_frac_digits] = getUnixTimestampMultiplier(n);
    /// Truncate the fractional digits to the precision of the unit.
    if (frac_str.size() > max_frac_digits)
    {
        for (char c : frac_str.substr(max_frac_digits))
        {
            if (c < '0' || c > '9')
                return std::nullopt;
        }
        frac_str = frac_str.substr(0, max_frac_digits);
    }
    if (frac_str.empty())
        return n * multiplier;

    auto frac = tryParseInt64(frac_str);
    if (!frac)
        return std::nullopt;
    auto decimal_exp = static_cast<Int64>(frac_str.size());
    if (decimal_exp >= num_decimal_multipliers)
        return std::nullopt;
    n *= multiplier;
    Int64 scale = decimal_multipliers[decimal_exp];
    Int64 f = *frac * (multiplier / scale);

    if (is_negative)
    {
        if (n < MIN_INT64 + f)
            return std::nullopt;
        return n - f;
    }
    if (n > MAX_INT64 - f)
        return std::nullopt;
    return n + f;
}

std::optional<Int64> tryParseScientificUnixTimestamp(std::string_view s, Int64 decimal_exp)
{
    /// Negative exponents on a fractional mantissa are intentionally not supported (#11268).
    if (decimal_exp < 0)
        return std::nullopt;
    size_t dot_idx = s.find('.');
    if (dot_idx == std::string_view::npos)
    {
        auto n = tryParseInt64(s);
        if (!n)
            return std::nullopt;
        auto m = multiplyByDecimalExp(*n, decimal_exp);
        if (!m)
            return std::nullopt;
        return getUnixTimestampNanoseconds(*m);
    }

    std::string_view int_str = s.substr(0, dot_idx);
    std::string_view frac_str = s.substr(dot_idx + 1);
    if (decimal_exp >= static_cast<Int64>(frac_str.size()))
    {
        /// The exponent shifts the decimal point past every fractional digit.
        auto n = tryParseDecimalMantissaAsInt(int_str, frac_str);
        if (!n)
            return std::nullopt;
        auto m = multiplyByDecimalExp(*n, decimal_exp - static_cast<Int64>(frac_str.size()));
        if (!m)
            return std::nullopt;
        return getUnixTimestampNanoseconds(*m);
    }

    /// The exponent leaves fractional digits, e.g. 1.784144612388E9 == 1784144612.388.
    if (decimal_exp >= num_decimal_multipliers)
        return std::nullopt;
    auto decimal_exp_int = static_cast<size_t>(decimal_exp);
    String shifted_int_str = String{s.substr(0, dot_idx)} + String{frac_str.substr(0, decimal_exp_int)};
    return tryParseFractionalUnixTimestamp(shifted_int_str, frac_str.substr(decimal_exp_int));
}

Parsed parseDurationImpl(std::string_view s)
{
    Int64 ms = 0;
    try
    {
        ms = durationValue(s, 0);
    }
    catch (const Exception & e)
    {
        /// Not a fallback: the error is returned to be wrapped as Go wraps it.
        return fail(e.message());
    }
    if (ms < MIN_VALID_MILLI || MAX_VALID_MILLI < ms)
        return fail("duration " + GoCompat::quote(s) + " must be in the range [-2562047h47m16.854s, 2562047h47m16.854s]");
    return Parsed{ms * 1'000'000, {}};
}

Parsed parseTimeAtImpl(std::string_view s, Int64 now, Int64 local_tz_offset)
{
    if (s == "now")
        return Parsed{now, {}};
    const std::string_view s_orig = s;
    Int64 tz_offset = 0;
    if (s_orig.size() > 6)
    {
        /// Try parsing the timezone offset.
        std::string_view tz = s_orig.substr(s_orig.size() - 6);
        if ((tz[0] == '-' || tz[0] == '+') && tz[3] == ':')
        {
            bool is_plus = tz[0] == '+';
            auto parse_uint = [](std::string_view digits) -> std::optional<Int64>
            {
                if (!isDigit(digits, 0) || !isDigit(digits, 1))
                    return std::nullopt;
                return (digits[0] - '0') * 10 + (digits[1] - '0');
            };
            auto hour = parse_uint(tz.substr(1, 2));
            if (!hour)
                return fail("cannot parse hour from timezone offset " + GoCompat::quote(tz) + ": "
                    + GoCompat::numErrorText("ParseUint", tz.substr(1, 2), GoCompat::StrconvError::Syntax));
            auto minute = parse_uint(tz.substr(4));
            if (!minute)
                return fail("cannot parse minute from timezone offset " + GoCompat::quote(tz) + ": "
                    + GoCompat::numErrorText("ParseUint", tz.substr(4), GoCompat::StrconvError::Syntax));
            tz_offset = (*hour * 3600 + *minute * 60) * 1'000'000'000;
            if (is_plus)
                tz_offset = -tz_offset;
            s = s_orig.substr(0, s_orig.size() - 6);
        }
        else
        {
            if (!s.ends_with('Z'))
                tz_offset = -local_tz_offset * 1'000'000'000;
            else
                s.remove_suffix(1);
        }
    }
    if (s.ends_with('Z'))
        s.remove_suffix(1);
    if ((!s.empty() && (static_cast<UInt8>(s.back()) > '9' || s[0] == '-')) || s.starts_with("now"))
    {
        /// A duration relative to the current time.
        if (s.starts_with("now"))
            s.remove_prefix(3);
        Parsed d = parseDurationImpl(s);
        if (!d.ok())
            return d;
        if (d.value < 0)
            d.value = -d.value;
        return Parsed{subInt64NoOverflow(now, d.value), {}};
    }
    if (s.size() == 4)
        return parseTimeLayout(layoutYear(), s, tz_offset);
    if (s_orig.find('-') == std::string_view::npos)
    {
        auto nsec = tryParseUnixTimestamp(s_orig);
        if (!nsec)
            return fail("cannot parse numeric timestamp " + GoCompat::quote(s_orig));
        return Parsed{*nsec, {}};
    }
    if (s.size() == 7)
        return parseTimeLayout(layoutDate(2, "2006-01"), s, tz_offset);
    if (s.size() == 10)
        return parseTimeLayout(layoutDate(3, "2006-01-02"), s, tz_offset);
    if (s.size() == 13)
        return parseTimeLayout(layoutDate(4, "2006-01-02T15"), s, tz_offset);
    if (s.size() == 16)
        return parseTimeLayout(layoutDate(5, "2006-01-02T15:04"), s, tz_offset);
    if (s.size() == 19)
        return parseTimeLayout(layoutDate(6, "2006-01-02T15:04:05"), s, tz_offset);
    return parseTimeLayout(layoutDate(7, "2006-01-02T15:04:05Z07:00"), s_orig, 0);
}

Parsed parseTimeMsecImpl(std::string_view s, Int64 now, Int64 local_tz_offset)
{
    Parsed nsecs = parseTimeAtImpl(s, now, local_tz_offset);
    if (!nsecs.ok())
        return nsecs;
    return Parsed{GoCompat::float64ToInt64(GoCompat::round(static_cast<Float64>(nsecs.value) / 1e6)), {}};
}

/// `prometheusMinTimeFormatted` and `prometheusMaxTimeFormatted`: the times Prometheus clients send for "no limit".
constexpr std::string_view PROMETHEUS_MIN_TIME_FORMATTED = "-292273086-05-16T16:47:06Z";
constexpr std::string_view PROMETHEUS_MAX_TIME_FORMATTED = "292277025-08-18T07:12:54.999999999Z";
constexpr Int64 MIN_TIME_MSECS = 0;
constexpr Int64 MAX_TIME_MSECS = MAX_INT64 / 1'000'000;
constexpr Int64 MAX_DURATION_MSECS = 100LL * 365 * 24 * 3600 * 1000;

}


Int64 parseTimeAt(std::string_view s, Int64 now, Int64 local_tz_offset)
{
    Parsed res = parseTimeAtImpl(s, now, local_tz_offset);
    if (!res.ok())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "{}", res.error);
    return res.value;
}

Int64 parseTimeMsec(std::string_view s, Int64 now, Int64 local_tz_offset)
{
    Parsed res = parseTimeMsecImpl(s, now, local_tz_offset);
    if (!res.ok())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "{}", res.error);
    return res.value;
}

std::optional<Int64> tryParseUnixTimestamp(std::string_view s)
{
    size_t exp_idx = s.find('e');
    if (exp_idx == std::string_view::npos)
        exp_idx = s.find('E');
    if (exp_idx != std::string_view::npos)
    {
        /// A scientific number such as 1.234e5.
        auto decimal_exp = tryParseInt64(s.substr(exp_idx + 1));
        if (!decimal_exp)
            return std::nullopt;
        return tryParseScientificUnixTimestamp(s.substr(0, exp_idx), *decimal_exp);
    }

    size_t dot_idx = s.find('.');
    if (dot_idx == std::string_view::npos)
    {
        auto n = tryParseInt64(s);
        if (!n)
            return std::nullopt;
        return getUnixTimestampNanoseconds(*n);
    }
    return tryParseFractionalUnixTimestamp(s.substr(0, dot_idx), s.substr(dot_idx + 1));
}

Int64 parseDuration(std::string_view s)
{
    Parsed res = parseDurationImpl(s);
    if (!res.ok())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "{}", res.error);
    return res.value;
}

Int64 getTime(std::string_view arg_key, std::string_view value, Int64 default_ms, Int64 now, Int64 local_tz_offset)
{
    if (value.empty())
        return default_ms - default_ms % 1000;
    if (value == PROMETHEUS_MIN_TIME_FORMATTED)
        return MIN_TIME_MSECS;
    if (value == PROMETHEUS_MAX_TIME_FORMATTED)
        return MAX_TIME_MSECS;
    Parsed msecs = parseTimeMsecImpl(value, now, local_tz_offset);
    if (!msecs.ok())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "cannot parse {}={}: {}", arg_key, value, msecs.error);
    if (msecs.value < MIN_TIME_MSECS)
        return 0;
    if (msecs.value > MAX_TIME_MSECS)
        return MAX_TIME_MSECS;
    return msecs.value;
}

Int64 getDuration(std::string_view arg_key, std::string_view value, Int64 default_value)
{
    if (value.empty() || value == "undefined")
        return default_value;
    auto parsed = GoCompat::parseFloat(value);
    Float64 secs = parsed.value;
    if (parsed.error != GoCompat::StrconvError::None)
    {
        /// Not a number: a duration such as `5m`.
        Parsed d = parseDurationImpl(value);
        if (!d.ok())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cannot parse {}={}: {}", GoCompat::quote(arg_key), GoCompat::quote(value), d.error);
        /// `time.Duration.Seconds`
        secs = static_cast<Float64>(d.value / 1'000'000'000) + static_cast<Float64>(d.value % 1'000'000'000) / 1e9;
    }
    Int64 msecs = GoCompat::float64ToInt64(secs * 1e3);
    if (msecs <= 0 || msecs > MAX_DURATION_MSECS)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "{}={}ms is out of allowed range [{}ms ... {}ms]", arg_key, msecs, 1, MAX_DURATION_MSECS);
    return msecs;
}

bool getBool(std::string_view value)
{
    String lower = GoCompat::toLower(value);
    return !(lower.empty() || lower == "0" || lower == "f" || lower == "false" || lower == "no");
}

Int64 getInt(std::string_view arg_key, std::string_view value)
{
    if (value.empty())
        return 0;
    auto res = GoCompat::atoi(value);
    if (res.error != GoCompat::StrconvError::None)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "cannot parse integer {}={}: {}",
            GoCompat::quote(arg_key), GoCompat::quote(value), GoCompat::numErrorText("Atoi", value, res.error));
    return res.value;
}

}

}
