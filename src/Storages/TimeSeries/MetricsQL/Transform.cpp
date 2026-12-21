/// Ported from VictoriaMetrics `app/vmselect/promql/transform.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster + the 1.148.x fixes listed in docs (#11823: `running_avg`/`range_avg` count only non-NaN values;
/// #11423: `sort_by_label_numeric` with numbers too large for `float64`; #11561: negative `limit_offset` arguments).
/// The calendar code is ported from the Go standard library `time/time.go`, and `Regexp::replaceAll` from `regexp/regexp.go`
/// (BSD-3-Clause), Go 1.26; Go's license is in `src/Parsers/MetricsQL/GoCompat/LICENSE`.

#include <Storages/TimeSeries/MetricsQL/Common.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Rand.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#include <cctz/time_zone.h>
#include <Common/re2.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <numbers>
#include <optional>
#include <unordered_map>
#include <unordered_set>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
}

namespace MetricsQL
{

namespace
{

using Values = std::vector<Float64>;

bool isNaN(Float64 v)
{
    return v != v;
}

/// `strconv.ParseFloat(s, 64)`.
struct ParsedFloat
{
    Float64 value = 0;
    /// No error.
    bool ok = false;
    /// `ErrRange`: `value` is ±Inf, as Go returns it.
    bool range_error = false;
};

ParsedFloat parseFloat(std::string_view s)
{
    auto res = GoCompat::parseFloat(s);
    ParsedFloat parsed;
    parsed.value = res.value;
    parsed.ok = res.error == GoCompat::StrconvError::None;
    parsed.range_error = res.error == GoCompat::StrconvError::Range;
    return parsed;
}

/// `strconv.FormatFloat(f, fmt, prec, 64)`; `fmt.Sprintf("%g", f)` is `formatFloat(f, 'g', -1)`.
String formatFloat(Float64 f, char fmt, int prec)
{
    return GoCompat::formatFloat(f, fmt, prec);
}

/// `fmt`'s `%q` for strings, used in error messages.
String quote(std::string_view s)
{
    return GoCompat::quote(s);
}


/// Go's `regexp` on top of `re2`. Go and RE2 share the syntax and the leftmost-first semantics.
struct Regexp
{
    std::unique_ptr<re2::RE2> re;

    /// `Regexp.Match`: whether `s` contains a match.
    bool match(std::string_view s) const
    {
        return re->Match(s, 0, s.size(), re2::RE2::UNANCHORED, nullptr, 0);
    }

    /// `Regexp.ReplaceAll(src, repl)`, with `$` in `repl` expanded as by `Regexp.Expand`.
    String replaceAll(std::string_view src, std::string_view repl) const;

private:
    void expand(String & dst, std::string_view template_, const std::vector<std::string_view> & match) const;
};

/// `metricsql.CompileRegexp`
Regexp compileRegexp(const String & expr)
{
    re2::RE2::Options options;
    options.set_log_errors(false);
    auto re = std::make_unique<re2::RE2>(expr, options);
    if (!re->ok())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "error parsing regexp: {}", re->error());
    return Regexp{std::move(re)};
}

/// `metricsql.CompileRegexpAnchored`
Regexp compileRegexpAnchored(const String & expr)
{
    return compileRegexp("^(?:" + expr + ")$");
}

/// `extract` from Go's `regexp`: the name from a leading `name` or `{name}` in `str`, and the group number if the name is
/// a number (otherwise -1).
bool extractGroupName(std::string_view str, std::string_view & name, int & num, std::string_view & rest)
{
    if (str.empty())
        return false;
    bool brace = false;
    if (str[0] == '{')
    {
        brace = true;
        str = str.substr(1);
    }
    size_t i = 0;
    while (i < str.size())
    {
        auto [rune, size] = GoCompat::decodeRune(str.substr(i));
        /// ponytail: `unicode.IsDigit` is only checked for ASCII digits, since `GoCompat` has no `Nd` table;
        /// a non-ASCII digit in a `$name` reference ends the name here but not in Go.
        if (!GoCompat::isLetter(rune) && !(rune >= '0' && rune <= '9') && rune != '_')
            break;
        i += size;
    }
    if (i == 0)
        return false;
    name = str.substr(0, i);
    if (brace)
    {
        if (i >= str.size() || str[i] != '}')
            return false;
        ++i;
    }
    num = 0;
    for (char c : name)
    {
        if (c < '0' || c > '9' || num >= 100'000'000)
        {
            num = -1;
            break;
        }
        num = num * 10 + (c - '0');
    }
    if (name[0] == '0' && name.size() > 1)
        num = -1;
    rest = str.substr(i);
    return true;
}

void Regexp::expand(String & dst, std::string_view template_, const std::vector<std::string_view> & match) const
{
    auto group = [&](size_t i) -> std::optional<std::string_view>
    {
        if (i >= match.size() || match[i].data() == nullptr)
            return std::nullopt;
        return match[i];
    };
    while (!template_.empty())
    {
        size_t pos = template_.find('$');
        if (pos == std::string_view::npos)
            break;
        dst.append(template_.substr(0, pos));
        template_ = template_.substr(pos + 1);
        if (!template_.empty() && template_[0] == '$')
        {
            dst += '$';
            template_ = template_.substr(1);
            continue;
        }
        std::string_view name;
        int num = -1;
        std::string_view rest;
        if (!extractGroupName(template_, name, num, rest))
        {
            dst += '$';
            continue;
        }
        template_ = rest;
        if (num >= 0)
        {
            if (auto g = group(static_cast<size_t>(num)))
                dst.append(*g);
        }
        else
        {
            const auto & names = re->NamedCapturingGroups();
            auto it = names.find(String{name});
            if (it != names.end())
            {
                if (auto g = group(static_cast<size_t>(it->second)))
                    dst.append(*g);
            }
        }
    }
    dst.append(template_);
}

String Regexp::replaceAll(std::string_view src, std::string_view repl) const
{
    /// `replaceAll` from Go's `regexp`.
    const bool need_groups = repl.find('$') != std::string_view::npos;
    const size_t nmatch = need_groups ? static_cast<size_t>(re->NumberOfCapturingGroups()) + 1 : 1;
    std::vector<std::string_view> match(nmatch);

    String buf;
    size_t last_match_end = 0;
    size_t search_pos = 0;
    const size_t end_pos = src.size();
    while (search_pos <= end_pos)
    {
        if (!re->Match(src, search_pos, end_pos, re2::RE2::UNANCHORED, match.data(), static_cast<int>(nmatch)))
            break;
        size_t a0 = static_cast<size_t>(match[0].data() - src.data());
        size_t a1 = a0 + match[0].size();

        buf.append(src.substr(last_match_end, a0 - last_match_end));

        /// Insert the replacement, but not for a match of the empty string immediately after another match.
        if (a1 > last_match_end || a0 == 0)
        {
            if (need_groups)
                expand(buf, repl, match);
            else
                buf.append(repl);
        }
        last_match_end = a1;

        /// Advance past this match; always advance at least one character.
        size_t width = GoCompat::decodeRune(src.substr(search_pos)).second;
        if (search_pos + width > a1)
            search_pos += width;
        else if (search_pos + 1 > a1)
            ++search_pos;
        else
            search_pos = a1;
    }
    buf.append(src.substr(last_match_end));
    return buf;
}


/// The calendar computations of Go's `time` package for `time.Unix(sec, 0).UTC()`, with Go's integer wraparound,
/// so that the results match Go for any `int64` input.
namespace gotime
{

constexpr UInt64 seconds_per_day = 86400;
constexpr UInt64 seconds_per_hour = 3600;
constexpr UInt64 seconds_per_minute = 60;
/// `unixToInternal + internalToAbsolute` in `time/time.go`.
constexpr UInt64 unix_to_absolute = 9223372028741760000ULL;
constexpr UInt64 absolute_years = 292277022400ULL;
constexpr UInt32 march_thru_december = 306;

UInt64 absSec(Int64 unix_sec)
{
    return static_cast<UInt64>(unix_sec) + unix_to_absolute;
}

struct Split
{
    UInt64 century;
    Int64 cyear;
    Int64 ayday;
};

Split split(UInt64 days)
{
    UInt64 d = 4 * days + 3;
    UInt64 century = d / 146097;
    UInt32 cd = static_cast<UInt32>(d % 146097) | 3;
    UInt64 product = UInt64{2939745} * cd;
    UInt32 hi = static_cast<UInt32>(product >> 32);
    UInt32 lo = static_cast<UInt32>(product);
    return Split{century, static_cast<Int64>(hi), static_cast<Int64>(lo / 2939745 / 4)};
}

Int64 janFeb(Int64 ayday)
{
    return ayday >= march_thru_december ? 1 : 0;
}

/// `absYday.split`: the month (counted from March) and the day of the month.
std::pair<Int64, Int64> splitYday(Int64 ayday)
{
    UInt32 d = 2141 * static_cast<UInt32>(ayday) + 197913;
    return {static_cast<Int64>(d >> 16), 1 + static_cast<Int64>((d & 0xFFFF) / 2141)};
}

Int64 year(const Split & s)
{
    return static_cast<Int64>(s.century * 100 - absolute_years) + s.cyear + janFeb(s.ayday);
}

Int64 year(Int64 sec)
{
    return year(split(absSec(sec) / seconds_per_day));
}

Int64 month(Int64 sec)
{
    Split s = split(absSec(sec) / seconds_per_day);
    return splitYday(s.ayday).first - janFeb(s.ayday) * 12;
}

Int64 day(Int64 sec)
{
    Split s = split(absSec(sec) / seconds_per_day);
    return splitYday(s.ayday).second;
}

Int64 weekday(Int64 sec)
{
    /// `Wednesday` is 3.
    return static_cast<Int64>((absSec(sec) / seconds_per_day + 3) % 7);
}

Int64 yearDay(Int64 sec)
{
    Split s = split(absSec(sec) / seconds_per_day);
    Int64 jf = janFeb(s.ayday);
    Int64 y4ok = s.cyear % 4 == 0 ? 1 : 0;
    Int64 y100ok = s.cyear != 0 ? 1 : 0;
    Int64 y400ok = s.century % 4 == 0 ? 1 : 0;
    Int64 leap = y4ok & (y100ok | y400ok);
    return s.ayday + (1 + 31 + 28) + (leap & ~jf) - 365 * jf;
}

Int64 hour(Int64 sec)
{
    return static_cast<Int64>(absSec(sec) % seconds_per_day) / static_cast<Int64>(seconds_per_hour);
}

Int64 minute(Int64 sec)
{
    return static_cast<Int64>(absSec(sec) % seconds_per_hour) / static_cast<Int64>(seconds_per_minute);
}

}


/// Keeps the groups of series in the order they were first seen. VictoriaMetrics iterates a Go map here,
/// so its order is random; a fixed order is what the port gives instead.
template <typename T>
struct OrderedGroups
{
    std::vector<std::pair<String, T>> items;
    std::unordered_map<String, size_t> index;

    T & operator[](const String & key)
    {
        auto [it, inserted] = index.try_emplace(key, items.size());
        if (inserted)
            items.emplace_back(key, T{});
        return items[it->second].second;
    }

    size_t size() const { return items.size(); }
};


const std::unordered_set<std::string_view> & transformFuncsKeepMetricName()
{
    /// `range_sddev` is misspelled in VictoriaMetrics, so `range_stddev` drops the metric name.
    static const std::unordered_set<std::string_view> names = {
        "ceil",
        "clamp",
        "clamp_max",
        "clamp_min",
        "floor",
        "interpolate",
        "keep_last_value",
        "keep_next_value",
        "range_avg",
        "range_first",
        "range_last",
        "range_linear_regression",
        "range_max",
        "range_min",
        "range_normalize",
        "range_quantile",
        "range_stdvar",
        "range_sddev",
        "round",
        "running_avg",
        "running_max",
        "running_min",
        "smooth_exponential",
    };
    return names;
}

bool useFma(const TransformFuncArg & tfa)
{
    return tfa.ec->settings->exp_with_fma;
}

template <typename TF>
TimeseriesList doTransformValues(TimeseriesList & arg, TF && tf, const FuncExpr & fe)
{
    String name = GoCompat::toLower(fe.name);
    bool keep_metric_names = fe.keep_metric_names;
    if (transformFuncsKeepMetricName().contains(name))
        keep_metric_names = true;
    for (auto & ts : arg)
    {
        if (!keep_metric_names)
            ts->metric_name.resetMetricGroup();
        tf(ts->values);
    }
    return arg;
}

TransformFunc newTransformFuncOneArg(std::function<Float64(Float64 v, bool use_fma)> tf)
{
    return [tf](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        expectTransformArgsNum(args, 1);
        bool use_fma = useFma(tfa);
        return doTransformValues(
            args[0],
            [&](Values & values)
            {
                for (auto & v : values)
                    v = tf(v, use_fma);
            },
            *tfa.fe);
    };
}

TransformFunc newTransformFuncOneArg(Float64 (*tf)(Float64))
{
    return newTransformFuncOneArg([tf](Float64 v, bool) { return tf(v); });
}

TimeseriesList transformAbsent(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    auto & tss = args[0];
    TimeseriesList rvs = getAbsentTimeseries(*tfa.ec, *tfa.fe->args[0]);
    if (tss.empty())
        return rvs;
    for (size_t i = 0; i < tss[0]->values.size(); ++i)
    {
        bool is_absent = true;
        for (const auto & ts : tss)
        {
            if (!isNaN(ts->values[i]))
            {
                is_absent = false;
                break;
            }
        }
        if (!is_absent)
            rvs[0]->values[i] = nan;
    }
    return rvs;
}

TimeseriesList transformClamp(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 3);
    auto mins = getScalar(args[1], 1);
    auto maxs = getScalar(args[2], 2);
    return doTransformValues(
        args[0],
        [&](Values & values)
        {
            for (size_t i = 0; i < values.size(); ++i)
            {
                Float64 v = values[i];
                if (v > maxs[i])
                    values[i] = maxs[i];
                else if (v < mins[i])
                    values[i] = mins[i];
            }
        },
        *tfa.fe);
}

TimeseriesList transformClampMax(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto maxs = getScalar(args[1], 1);
    return doTransformValues(
        args[0],
        [&](Values & values)
        {
            for (size_t i = 0; i < values.size(); ++i)
                if (values[i] > maxs[i])
                    values[i] = maxs[i];
        },
        *tfa.fe);
}

TimeseriesList transformClampMin(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto mins = getScalar(args[1], 1);
    return doTransformValues(
        args[0],
        [&](Values & values)
        {
            for (size_t i = 0; i < values.size(); ++i)
                if (values[i] < mins[i])
                    values[i] = mins[i];
        },
        *tfa.fe);
}

/// `newTransformFuncDateTime`: `f` gets the Unix time in seconds of `time.Unix(int64(v), 0).UTC()`.
TransformFunc newTransformFuncDateTime(Int64 (*f)(Int64 sec))
{
    return [f](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        if (args.size() > 1)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "too many args; got {}; want up to {}", args.size(), 1);
        TimeseriesList arg;
        if (args.empty())
            arg = evalTime(*tfa.ec);
        else
            arg = args[0];
        return doTransformValues(
            arg,
            [&](Values & values)
            {
                for (auto & v : values)
                {
                    if (isNaN(v))
                        continue;
                    v = static_cast<Float64>(f(GoCompat::float64ToInt64(v)));
                }
            },
            *tfa.fe);
    };
}

bool isLeapYear(UInt32 y)
{
    if (y % 4 != 0)
        return false;
    if (y % 100 != 0)
        return true;
    return y % 400 == 0;
}

constexpr int days_in_month[13] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

Int64 transformDaysInMonth(Int64 sec)
{
    Int64 m = gotime::month(sec);
    if (m == 2 && isLeapYear(static_cast<UInt32>(gotime::year(sec))))
        return 29;
    return days_in_month[m];
}

TimeseriesList transformBucketsLimit(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    Int64 limit = getIntNumber(args[0], 0);
    if (limit <= 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "limit must be greater than 0; got {}", limit);
    if (limit < 3)
    {
        /// Preserve the first and the last bucket for better accuracy for min and max values.
        limit = 3;
    }
    TimeseriesList tss = vmrangeBucketsToLE(args[1]);
    if (tss.empty())
        return {};
    size_t points_count = tss[0]->values.size();

    /// Group timeseries by all MetricGroup+tags excluding `le` tag.
    struct X
    {
        Float64 le = 0;
        Float64 hits = 0;
        TimeseriesPtr ts;
    };
    OrderedGroups<std::vector<X>> m;
    for (const auto & ts : tss)
    {
        std::string_view le_str = ts->metric_name.getTagValueOrEmpty("le");
        if (le_str.empty())
            continue;
        auto le = parseFloat(le_str);
        if (!le.ok)
            continue;
        MetricName mn = ts->metric_name;
        mn.removeTag("le");
        m[marshalMetricNameSorted(mn)].push_back(X{le.value, 0, ts});
    }

    /// Remove buckets with the smallest counters.
    TimeseriesList rvs;
    rvs.reserve(tss.size());
    for (auto & [_, le_group] : m.items)
    {
        if (le_group.size() <= static_cast<size_t>(limit))
        {
            for (const auto & xx : le_group)
                rvs.push_back(xx.ts);
            continue;
        }

        GoCompat::sortSlice(le_group.begin(), le_group.end(), [](const X & a, const X & b) { return a.le < b.le; });
        for (size_t n = 0; n < points_count; ++n)
        {
            Float64 prev_value = 0;
            for (auto & xx : le_group)
            {
                Float64 value = xx.ts->values[n];
                xx.hits += value - prev_value;
                prev_value = value;
            }
        }

        /// Remove buckets that are consecutively empty at left and right ends to obtain more accurate max and min values.
        const Float64 epsilon = 1e-9;
        auto is_empty_bucket = [&](Float64 hits) { return !isNaN(hits) && GoCompat::abs(hits) < epsilon; };
        ptrdiff_t l = 0;
        ptrdiff_t r = static_cast<ptrdiff_t>(le_group.size()) - 1;
        while (r - l + 1 > limit && is_empty_bucket(le_group[r].hits))
            --r;
        while (r - l + 1 > limit && is_empty_bucket(le_group[l].hits))
            ++l;
        std::vector<X> group(le_group.begin() + l, le_group.begin() + r + 1);

        while (group.size() > static_cast<size_t>(limit))
        {
            /// Preserve the first and the last bucket for better accuracy for min and max values.
            size_t xx_min_idx = 1;
            Float64 min_merge_hits = group[1].hits + group[2].hits;
            /// Go: `for i := range leGroup[1 : len(leGroup)-2]`.
            for (size_t i = 0; i + 3 < group.size(); ++i)
            {
                Float64 merge_hits = group[i + 1].hits + group[i + 2].hits;
                if (merge_hits < min_merge_hits)
                {
                    xx_min_idx = i + 1;
                    min_merge_hits = merge_hits;
                }
            }
            group[xx_min_idx + 1].hits += group[xx_min_idx].hits;
            group.erase(group.begin() + static_cast<ptrdiff_t>(xx_min_idx));
        }
        for (const auto & xx : group)
            rvs.push_back(xx.ts);
    }
    return rvs;
}

TimeseriesList transformPrometheusBuckets(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    return vmrangeBucketsToLE(args[0]);
}

struct LeTimeseries
{
    Float64 le = 0;
    TimeseriesPtr ts;
};

using LeGroups = OrderedGroups<std::vector<LeTimeseries>>;

LeGroups groupLeTimeseries(const TimeseriesList & tss)
{
    LeGroups m;
    for (const auto & ts : tss)
    {
        std::string_view tag_value = ts->metric_name.getTagValueOrEmpty("le");
        if (tag_value.empty())
            continue;
        auto le = parseFloat(tag_value);
        if (!le.ok)
            continue;
        ts->metric_name.resetMetricGroup();
        ts->metric_name.removeTag("le");
        m[marshalMetricTagsSorted(ts->metric_name)].push_back(LeTimeseries{le.value, ts});
    }
    return m;
}

void sortByLe(std::vector<LeTimeseries> & xss)
{
    GoCompat::sortSlice(xss.begin(), xss.end(), [](const LeTimeseries & a, const LeTimeseries & b) { return a.le < b.le; });
}

void fixBrokenBuckets(size_t i, std::vector<LeTimeseries> & xss)
{
    /// Buckets are sorted by le, so their values must be in ascending order, since the upper bucket includes all
    /// the lower buckets. A NaN or smaller upper bucket value is replaced by the lower bucket value.
    if (xss.size() < 2)
        return;
    Float64 v_prev = xss[0].ts->values[i];
    if (isNaN(v_prev))
    {
        v_prev = 0;
        xss[0].ts->values[i] = v_prev;
    }
    for (size_t j = 1; j < xss.size(); ++j)
    {
        Float64 v = xss[j].ts->values[i];
        if (isNaN(v) || v_prev > v)
            xss[j].ts->values[i] = v_prev;
        else
            v_prev = v;
    }
}

void mergeSameLE(std::vector<LeTimeseries> & xss)
{
    /// Merge buckets with identical le values.
    size_t dst_size = 1;
    size_t xs_dst = 0;
    for (size_t j = 1; j < xss.size(); ++j)
    {
        LeTimeseries xs = xss[j];
        if (xs.le != xss[xs_dst].le)
        {
            xss[dst_size] = xs;
            xs_dst = dst_size;
            ++dst_size;
            continue;
        }
        auto & dst_values = xss[xs_dst].ts->values;
        const auto & src_values = xs.ts->values;
        for (size_t k = 0; k < src_values.size(); ++k)
            dst_values[k] += src_values[k];
    }
    xss.resize(dst_size);
}

TimeseriesPtr copyWithBoundsLabel(const Timeseries & src, const String & bounds_label, std::string_view value)
{
    TimeseriesPtr ts = copyTimeseriesShallowTimestamps(src);
    ts->metric_name.removeTag(bounds_label);
    ts->metric_name.addTag(bounds_label, value);
    return ts;
}

TimeseriesList transformHistogramShare(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() < 2 || args.size() > 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want 2...3", args.size());
    auto les = getScalar(args[0], 0);

    /// Convert buckets with `vmrange` labels to buckets with `le` labels.
    TimeseriesList tss = vmrangeBucketsToLE(args[1]);

    String bounds_label;
    if (args.size() > 2)
        bounds_label = getString(args[2], 2);

    LeGroups m = groupLeTimeseries(tss);

    struct Share
    {
        Float64 q;
        Float64 lower;
        Float64 upper;
    };
    auto share = [](size_t i, const std::vector<Float64> & les_, std::vector<LeTimeseries> & xss) -> Share
    {
        Float64 le_req = les_[i];
        if (isNaN(le_req) || xss.empty())
            return {nan, nan, nan};
        if (le_req < 0)
            return {0, 0, 0};
        if (GoCompat::isInf(le_req, 1))
            return {1, 1, 1};
        fixBrokenBuckets(i, xss);
        Float64 v_prev = 0;
        Float64 le_prev = 0;
        for (const auto & xs : xss)
        {
            Float64 v = xs.ts->values[i];
            Float64 le = xs.le;
            if (le_req >= le)
            {
                v_prev = v;
                le_prev = le;
                continue;
            }
            /// precondition: le_prev <= le_req < le
            Float64 v_last = xss.back().ts->values[i];
            Float64 lower = v_prev / v_last;
            if (GoCompat::isInf(le, 1))
                return {lower, lower, 1};
            if (le_prev == le_req)
                return {lower, lower, lower};
            Float64 upper = v / v_last;
            Float64 q = lower + (v - v_prev) / v_last * (le_req - le_prev) / (le - le_prev);
            return {q, lower, upper};
        }
        /// precondition: le_req > le_last
        return {1, 1, 1};
    };

    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, xss] : m.items)
    {
        sortByLe(xss);
        mergeSameLE(xss);
        TimeseriesPtr dst = xss[0].ts;
        TimeseriesPtr ts_lower;
        TimeseriesPtr ts_upper;
        if (!bounds_label.empty())
        {
            ts_lower = copyWithBoundsLabel(*dst, bounds_label, "lower");
            ts_upper = copyWithBoundsLabel(*dst, bounds_label, "upper");
        }
        for (size_t i = 0; i < dst->values.size(); ++i)
        {
            Share s = share(i, les, xss);
            dst->values[i] = s.q;
            if (!bounds_label.empty())
            {
                ts_lower->values[i] = s.lower;
                ts_upper->values[i] = s.upper;
            }
        }
        rvs.push_back(dst);
        if (!bounds_label.empty())
        {
            rvs.push_back(ts_lower);
            rvs.push_back(ts_upper);
        }
    }
    return rvs;
}

TimeseriesList transformHistogramFraction(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 3);
    auto lowerles = getScalar(args[0], 0);
    auto upperles = getScalar(args[1], 1);
    if (lowerles[0] >= upperles[0])
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "lower le cannot be greater than upper le; got lower le: {}, upper le: {}",
            formatFloat(lowerles[0], 'f', 6),
            formatFloat(upperles[0], 'f', 6));

    /// Convert buckets with `vmrange` labels to buckets with `le` labels.
    TimeseriesList tss = vmrangeBucketsToLE(args[2]);

    LeGroups m = groupLeTimeseries(tss);

    auto fraction = [](size_t i, Float64 lowerle, Float64 upperle, std::vector<LeTimeseries> & xss) -> Float64
    {
        if (isNaN(lowerle) || isNaN(upperle) || xss.empty())
            return nan;
        fixBrokenBuckets(i, xss);
        auto share = [&](Float64 le_req) -> Float64
        {
            if (le_req < 0)
                return 0;
            if (GoCompat::isInf(le_req, 1))
                return 1;
            Float64 v_prev = 0;
            Float64 le_prev = 0;
            for (const auto & xs : xss)
            {
                Float64 v = xs.ts->values[i];
                Float64 le = xs.le;
                if (le_req >= le)
                {
                    v_prev = v;
                    le_prev = le;
                    continue;
                }
                /// precondition: le_prev <= le_req < le
                Float64 v_last = xss.back().ts->values[i];
                Float64 lower = v_prev / v_last;
                if (GoCompat::isInf(le, 1))
                    return lower;
                if (le_prev == le_req)
                    return lower;
                return lower + (v - v_prev) / v_last * (le_req - le_prev) / (le - le_prev);
            }
            return 1;
        };
        return share(upperle) - share(lowerle);
    };

    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, xss] : m.items)
    {
        sortByLe(xss);
        mergeSameLE(xss);
        TimeseriesPtr dst = xss[0].ts;
        for (size_t i = 0; i < dst->values.size(); ++i)
            dst->values[i] = fraction(i, lowerles[i], upperles[i], xss);
        rvs.push_back(dst);
    }
    return rvs;
}

Float64 avgForLeTimeseries(size_t i, const std::vector<LeTimeseries> & xss)
{
    Float64 le_prev = 0;
    Float64 v_prev = 0;
    Float64 sum = 0;
    Float64 weight_total = 0;
    for (const auto & xs : xss)
    {
        if (GoCompat::isInf(xs.le, 0))
            continue;
        Float64 le = xs.le;
        Float64 n = (le + le_prev) / 2;
        Float64 v = xs.ts->values[i];
        Float64 weight = v - v_prev;
        sum += n * weight;
        weight_total += weight;
        le_prev = le;
        v_prev = v;
    }
    if (weight_total == 0)
        return nan;
    return sum / weight_total;
}

Float64 stdvarForLeTimeseries(size_t i, const std::vector<LeTimeseries> & xss)
{
    Float64 le_prev = 0;
    Float64 v_prev = 0;
    Float64 sum = 0;
    Float64 sum2 = 0;
    Float64 weight_total = 0;
    for (const auto & xs : xss)
    {
        if (GoCompat::isInf(xs.le, 0))
            continue;
        Float64 le = xs.le;
        Float64 n = (le + le_prev) / 2;
        Float64 v = xs.ts->values[i];
        Float64 weight = v - v_prev;
        sum += n * weight;
        sum2 += n * n * weight;
        weight_total += weight;
        le_prev = le;
        v_prev = v;
    }
    if (weight_total == 0)
        return nan;
    Float64 avg = sum / weight_total;
    Float64 avg2 = sum2 / weight_total;
    Float64 stdvar = avg2 - avg * avg;
    if (stdvar < 0)
    {
        /// Correct possible calculation error.
        stdvar = 0;
    }
    return stdvar;
}

template <typename F>
TimeseriesList transformHistogramStat(TransformFuncArg & tfa, F && f)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList tss = vmrangeBucketsToLE(args[0]);
    LeGroups m = groupLeTimeseries(tss);
    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, xss] : m.items)
    {
        sortByLe(xss);
        TimeseriesPtr dst = xss[0].ts;
        for (size_t i = 0; i < dst->values.size(); ++i)
            dst->values[i] = f(i, xss);
        rvs.push_back(dst);
    }
    return rvs;
}

TimeseriesList transformHistogramAvg(TransformFuncArg & tfa)
{
    return transformHistogramStat(tfa, avgForLeTimeseries);
}

TimeseriesList transformHistogramStddev(TransformFuncArg & tfa)
{
    return transformHistogramStat(
        tfa, [](size_t i, const std::vector<LeTimeseries> & xss) { return GoCompat::sqrt(stdvarForLeTimeseries(i, xss)); });
}

TimeseriesList transformHistogramStdvar(TransformFuncArg & tfa)
{
    return transformHistogramStat(tfa, stdvarForLeTimeseries);
}

TimeseriesList transformHistogramQuantile(TransformFuncArg & tfa);

/// `copyTimeseries`
TimeseriesList copyTimeseries(const TimeseriesList & tss)
{
    TimeseriesList rvs;
    rvs.reserve(tss.size());
    for (const auto & src : tss)
        rvs.push_back(copyTimeseriesShallowTimestamps(*src));
    return rvs;
}

TimeseriesList transformHistogramQuantiles(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() < 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args: {}; expecting at least 3 args", args.size());
    String dst_label = getString(args[0], 0);
    const TimeseriesList & tss_orig = args.back();
    /// Calculate quantile individually per each phi.
    TimeseriesList rvs;
    for (size_t i = 0; i + 2 < args.size(); ++i)
    {
        const TimeseriesList & phi_arg = args[1 + i];
        auto phis = getScalar(phi_arg, static_cast<int>(i));
        String phi_str = formatFloat(phis[0], 'g', -1);
        TransformFuncArg tfa_tmp;
        tfa_tmp.ec = tfa.ec;
        tfa_tmp.fe = tfa.fe;
        tfa_tmp.args = {phi_arg, copyTimeseries(tss_orig)};
        TimeseriesList tss_tmp = transformHistogramQuantile(tfa_tmp);
        for (auto & ts : tss_tmp)
        {
            ts->metric_name.removeTag(dst_label);
            ts->metric_name.addTag(dst_label, phi_str);
        }
        rvs.insert(rvs.end(), tss_tmp.begin(), tss_tmp.end());
    }
    return rvs;
}

TimeseriesList transformHistogramQuantile(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() < 2 || args.size() > 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want 2...3", args.size());
    auto phis = getScalar(args[0], 0);

    /// Convert buckets with `vmrange` labels to buckets with `le` labels.
    TimeseriesList tss = vmrangeBucketsToLE(args[1]);
    String bounds_label;
    if (args.size() > 2)
        bounds_label = getString(args[2], 2);

    LeGroups m = groupLeTimeseries(tss);

    auto last_non_inf = [](const std::vector<LeTimeseries> & xss) -> Float64
    {
        for (size_t n = xss.size(); n > 0; --n)
        {
            if (!GoCompat::isInf(xss[n - 1].le, 0))
                return xss[n - 1].le;
        }
        return nan;
    };
    struct Quantile
    {
        Float64 q;
        Float64 lower;
        Float64 upper;
    };
    auto quantile_ = [&](size_t i, std::vector<LeTimeseries> & xss) -> Quantile
    {
        Float64 phi = phis[i];
        if (isNaN(phi))
            return {nan, nan, nan};
        fixBrokenBuckets(i, xss);
        Float64 v_last = 0;
        if (!xss.empty())
            v_last = xss.back().ts->values[i];
        if (v_last == 0)
            return {nan, nan, nan};
        if (phi < 0)
            return {-inf, -inf, xss[0].ts->values[i]};
        if (phi > 1)
            return {inf, v_last, inf};
        Float64 v_req = v_last * phi;
        Float64 v_prev = 0;
        Float64 le_prev = 0;
        for (const auto & xs : xss)
        {
            Float64 v = xs.ts->values[i];
            Float64 le = xs.le;
            if (v <= 0)
            {
                /// Skip zero buckets.
                le_prev = le;
                continue;
            }
            if (v < v_req)
            {
                v_prev = v;
                le_prev = le;
                continue;
            }
            if (GoCompat::isInf(le, 0))
                break;
            if (v == v_prev)
                return {le_prev, le_prev, v};
            Float64 vv = le_prev + (le - le_prev) * (v_req - v_prev) / (v - v_prev);
            return {vv, le_prev, le};
        }
        Float64 vv = last_non_inf(xss);
        return {vv, vv, inf};
    };

    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, xss] : m.items)
    {
        sortByLe(xss);
        mergeSameLE(xss);
        TimeseriesPtr dst = xss[0].ts;
        TimeseriesPtr ts_lower;
        TimeseriesPtr ts_upper;
        if (!bounds_label.empty())
        {
            ts_lower = copyWithBoundsLabel(*dst, bounds_label, "lower");
            ts_upper = copyWithBoundsLabel(*dst, bounds_label, "upper");
        }
        for (size_t i = 0; i < dst->values.size(); ++i)
        {
            Quantile q = quantile_(i, xss);
            dst->values[i] = q.q;
            if (!bounds_label.empty())
            {
                ts_lower->values[i] = q.lower;
                ts_upper->values[i] = q.upper;
            }
        }
        rvs.push_back(dst);
        if (!bounds_label.empty())
        {
            rvs.push_back(ts_lower);
            rvs.push_back(ts_upper);
        }
    }
    return rvs;
}

Float64 runningSum(Float64 a, Float64 b, int)
{
    return a + b;
}

Float64 runningMax(Float64 a, Float64 b, int)
{
    if (a > b)
        return a;
    return b;
}

Float64 runningMin(Float64 a, Float64 b, int)
{
    if (a < b)
        return a;
    return b;
}

Float64 runningAvg(Float64 a, Float64 b, int idx)
{
    return a + (b - a) / static_cast<Float64>(idx + 1);
}

/// `skipLeadingNaNs`: the index of the first non-NaN value.
size_t skipLeadingNaNsOffset(const Values & values)
{
    size_t i = 0;
    while (i < values.size() && isNaN(values[i]))
        ++i;
    return i;
}

/// `skipTrailingNaNs`: the number of values up to the last non-NaN one.
size_t skipTrailingNaNsSize(std::span<const Float64> values)
{
    size_t n = values.size();
    while (n > 0 && isNaN(values[n - 1]))
        --n;
    return n;
}

TimeseriesList transformKeepLastValue(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        if (values.empty())
            continue;
        Float64 last_value = values[0];
        for (auto & v : values)
        {
            if (!isNaN(v))
            {
                last_value = v;
                continue;
            }
            v = last_value;
        }
    }
    return rvs;
}

TimeseriesList transformKeepNextValue(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        if (values.empty())
            continue;
        Float64 next_value = values.back();
        for (size_t i = values.size(); i > 0; --i)
        {
            Float64 v = values[i - 1];
            if (!isNaN(v))
            {
                next_value = v;
                continue;
            }
            values[i - 1] = next_value;
        }
    }
    return rvs;
}

TimeseriesList transformInterpolate(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        size_t begin = skipLeadingNaNsOffset(ts->values);
        size_t end = begin + skipTrailingNaNsSize(std::span<const Float64>(ts->values).subspan(begin));
        std::span<Float64> values(ts->values.data() + begin, end - begin);
        if (values.empty())
            continue;
        Float64 prev_value = nan;
        Float64 next_value = 0;
        for (size_t i = 0; i < values.size(); ++i)
        {
            if (!isNaN(values[i]))
                continue;
            if (i > 0)
                prev_value = values[i - 1];
            size_t j = i + 1;
            while (j < values.size())
            {
                if (!isNaN(values[j]))
                    break;
                ++j;
            }
            if (j >= values.size())
                next_value = prev_value;
            else
                next_value = values[j];
            if (isNaN(prev_value))
                prev_value = next_value;
            Float64 delta = (next_value - prev_value) / static_cast<Float64>(j - i + 1);
            while (i < j)
            {
                prev_value += delta;
                values[i] = prev_value;
                ++i;
            }
        }
    }
    return rvs;
}

using RunningFunc = Float64 (*)(Float64 a, Float64 b, int idx);

TimeseriesList doTransformRunning(TransformFuncArg & tfa, RunningFunc rf)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        ts->metric_name.resetMetricGroup();
        auto & values = ts->values;
        size_t begin = skipLeadingNaNsOffset(values);
        if (begin == values.size())
            continue;
        Float64 prev_value = values[begin];
        /// `n` is the number of non-NaN values already folded into `prev_value`.
        int n = 1;
        for (size_t i = begin + 1; i < values.size(); ++i)
        {
            Float64 v = values[i];
            if (!isNaN(v))
            {
                prev_value = rf(prev_value, v, n);
                ++n;
            }
            values[i] = prev_value;
        }
    }
    return rvs;
}

TransformFunc newTransformFuncRunning(RunningFunc rf)
{
    return [rf](TransformFuncArg & tfa) { return doTransformRunning(tfa, rf); };
}

void setLastValues(TimeseriesList & tss)
{
    for (auto & ts : tss)
    {
        size_t n = skipTrailingNaNsSize(ts->values);
        if (n == 0)
            continue;
        Float64 v_last = ts->values[n - 1];
        for (auto & v : ts->values)
            v = v_last;
    }
}

TransformFunc newTransformFuncRange(RunningFunc rf)
{
    return [rf](TransformFuncArg & tfa)
    {
        TimeseriesList rvs = doTransformRunning(tfa, rf);
        setLastValues(rvs);
        return rvs;
    };
}

TimeseriesList transformRangeNormalize(TransformFuncArg & tfa)
{
    TimeseriesList rvs;
    for (auto & tss : tfa.args)
    {
        for (auto & ts : tss)
        {
            auto & values = ts->values;
            Float64 v_min = inf;
            Float64 v_max = -inf;
            for (Float64 v : values)
            {
                if (isNaN(v))
                    continue;
                if (v < v_min)
                    v_min = v;
                if (v > v_max)
                    v_max = v;
            }
            Float64 d = v_max - v_min;
            if (GoCompat::isInf(d, 0))
                continue;
            for (auto & v : values)
                v = (v - v_min) / d;
            rvs.push_back(ts);
        }
    }
    return rvs;
}

/// `mean`
Float64 mean(const Values & values)
{
    Float64 sum = 0;
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (!isNaN(v))
        {
            sum += v;
            ++n;
        }
    }
    return sum / static_cast<Float64>(n);
}

TimeseriesList transformRangeTrimZscore(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto zs = getScalar(args[0], 0);
    Float64 z = 0;
    if (!zs.empty())
        z = GoCompat::abs(zs[0]);
    /// Trim samples with z-score above z.
    TimeseriesList & rvs = args[1];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        Float64 q_stddev = stddev(values);
        Float64 avg = mean(values);
        for (auto & v : values)
        {
            Float64 z_curr = GoCompat::abs(v - avg) / q_stddev;
            if (z_curr > z)
                v = nan;
        }
    }
    return rvs;
}

TimeseriesList transformRangeZscore(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        Float64 q_stddev = stddev(values);
        Float64 avg = mean(values);
        for (auto & v : values)
            v = (v - avg) / q_stddev;
    }
    return rvs;
}

TimeseriesList transformRangeTrimOutliers(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto ks = getScalar(args[0], 0);
    Float64 k = 0;
    if (!ks.empty())
        k = ks[0];
    /// Trim samples satisfying the `abs(v - range_median(q)) > k*range_mad(q)`
    TimeseriesList & rvs = args[1];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        Float64 d_max = k * mad(values);
        Float64 q_median = quantile(0.5, values);
        for (auto & v : values)
        {
            if (GoCompat::abs(v - q_median) > d_max)
                v = nan;
        }
    }
    return rvs;
}

TimeseriesList transformRangeTrimSpikes(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto phis = getScalar(args[0], 0);
    Float64 phi = 0;
    if (!phis.empty())
        phi = phis[0];
    /// Trim 100% * (phi / 2) samples with the lowest / highest values per each time series
    phi /= 2;
    Float64 phi_upper = 1 - phi;
    Float64 phi_lower = phi;
    TimeseriesList & rvs = args[1];
    Values values;
    for (auto & ts : rvs)
    {
        values.clear();
        auto & origin_values = ts->values;
        for (Float64 v : origin_values)
        {
            if (isNaN(v))
                continue;
            values.push_back(v);
        }
        GoCompat::sortFloat64s(values.begin(), values.end());
        Float64 v_max = quantileSorted(phi_upper, values);
        Float64 v_min = quantileSorted(phi_lower, values);
        for (auto & v : origin_values)
        {
            if (isNaN(v))
                continue;
            if (v > v_max)
                v = nan;
            else if (v < v_min)
                v = nan;
        }
    }
    return rvs;
}

TimeseriesList transformRangeLinearRegression(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        const auto & timestamps = ts->getTimestamps();
        if (timestamps.empty())
            continue;
        Int64 intercept_timestamp = timestamps[0];
        auto [v, k] = linearRegression(values, timestamps, intercept_timestamp);
        for (size_t i = 0; i < timestamps.size(); ++i)
            values[i] = v + k * static_cast<Float64>(timestamps[i] - intercept_timestamp) / 1e3;
    }
    return rvs;
}

template <typename F>
TimeseriesList transformRangeConst(TransformFuncArg & tfa, F && f)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        Float64 v = f(std::span<const Float64>(ts->values));
        for (auto & x : ts->values)
            x = v;
    }
    return rvs;
}

TimeseriesList transformRangeMAD(TransformFuncArg & tfa)
{
    return transformRangeConst(tfa, mad);
}

TimeseriesList transformRangeStddev(TransformFuncArg & tfa)
{
    return transformRangeConst(tfa, stddev);
}

TimeseriesList transformRangeStdvar(TransformFuncArg & tfa)
{
    return transformRangeConst(tfa, stdvar);
}

TimeseriesList transformRangeQuantile(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto phis = getScalar(args[0], 0);
    Float64 phi = 0;
    if (!phis.empty())
        phi = phis[0];
    TimeseriesList & rvs = args[1];
    Values values;
    for (auto & ts : rvs)
    {
        ptrdiff_t last_idx = -1;
        auto & origin_values = ts->values;
        values.clear();
        for (size_t i = 0; i < origin_values.size(); ++i)
        {
            Float64 v = origin_values[i];
            if (isNaN(v))
                continue;
            values.push_back(v);
            last_idx = static_cast<ptrdiff_t>(i);
        }
        if (last_idx >= 0)
        {
            GoCompat::sortFloat64s(values.begin(), values.end());
            origin_values[last_idx] = quantileSorted(phi, values);
        }
    }
    setLastValues(rvs);
    return rvs;
}

TimeseriesList transformRangeFirst(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & values = ts->values;
        size_t begin = skipLeadingNaNsOffset(values);
        if (begin == values.size())
            continue;
        Float64 v_first = values[begin];
        for (auto & v : values)
            v = v_first;
    }
    return rvs;
}

TimeseriesList transformRangeLast(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    setLastValues(rvs);
    return rvs;
}

TimeseriesList transformSmoothExponential(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    auto sfs = getScalar(args[1], 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & all_values = ts->values;
        size_t begin = skipLeadingNaNsOffset(all_values);
        for (size_t i = begin; i < all_values.size(); ++i)
        {
            if (!GoCompat::isInf(all_values[i], 0))
            {
                begin = i;
                break;
            }
        }
        if (begin == all_values.size())
            continue;
        Float64 avg = all_values[begin];
        for (size_t i = begin + 1; i < all_values.size(); ++i)
        {
            Float64 v = all_values[i];
            if (isNaN(v))
                continue;
            if (GoCompat::isInf(v, 0))
            {
                all_values[i] = avg;
                continue;
            }
            Float64 sf = sfs[i];
            if (isNaN(sf))
                sf = 1;
            if (sf < 0)
                sf = 0;
            if (sf > 1)
                sf = 1;
            avg = avg * (1 - sf) + v * sf;
            all_values[i] = avg;
        }
    }
    return rvs;
}

/// `removeCounterResetsMaybeNaNs`
void removeCounterResetsMaybeNaNs(Values & all_values)
{
    size_t begin = skipLeadingNaNsOffset(all_values);
    if (begin == all_values.size())
        return;
    Float64 correction = 0;
    Float64 prev_value = all_values[begin];
    for (size_t i = begin; i < all_values.size(); ++i)
    {
        Float64 v = all_values[i];
        if (isNaN(v))
            continue;
        Float64 d = v - prev_value;
        if (d < 0)
        {
            if ((-d * 8) < prev_value)
            {
                /// This is likely a partial counter reset.
                correction += prev_value - v;
            }
            else
            {
                correction += prev_value;
            }
        }
        prev_value = v;
        all_values[i] = v + correction;
    }
}

TimeseriesList transformRemoveResets(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
        removeCounterResetsMaybeNaNs(ts->values);
    return rvs;
}

bool areAllArgsScalar(const std::vector<TimeseriesList> & args)
{
    for (const auto & arg : args)
    {
        if (!isScalar(arg))
            return false;
    }
    return true;
}

TimeseriesList transformUnion(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.empty())
        return evalNumber(*tfa.ec, nan);

    if (areAllArgsScalar(args))
    {
        /// Special case for (v1,...,vN) where vX are scalars - return all the scalars as time series.
        TimeseriesList rvs(args.size());
        for (size_t i = 0; i < args.size(); ++i)
            rvs[i] = args[i][0];
        return rvs;
    }

    TimeseriesList rvs;
    rvs.reserve(args[0].size());
    std::unordered_set<String> m;
    for (auto & arg : args)
    {
        for (auto & ts : arg)
        {
            if (!m.insert(marshalMetricNameSorted(ts->metric_name)).second)
                continue;
            rvs.push_back(ts);
        }
    }
    return rvs;
}

std::vector<String> getStringArgsFrom(const std::vector<TimeseriesList> & args, size_t from)
{
    std::vector<String> res;
    for (size_t i = from; i < args.size(); ++i)
        res.push_back(getString(args[i], static_cast<int>(i)));
    return res;
}

void expectAtLeastArgs(const std::vector<TimeseriesList> & args, size_t n)
{
    if (args.size() < n)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "not enough args; got {}; want at least {}", args.size(), n);
}

TimeseriesList transformLabelKeep(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 1);
    std::vector<String> keep_labels = getStringArgsFrom(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
        ts->metric_name.removeTagsOn(keep_labels);
    return rvs;
}

TimeseriesList transformLabelDel(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 1);
    std::vector<String> del_labels = getStringArgsFrom(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
        ts->metric_name.removeTagsIgnoring(del_labels);
    return rvs;
}

/// `getStringPairs`: `args` here are the arguments starting at `from`; the argument numbers in errors count from `from`,
/// as in Go, which passes the sub-slice.
std::pair<std::vector<String>, std::vector<String>> getStringPairs(const std::vector<TimeseriesList> & args, size_t from)
{
    size_t n = args.size() - from;
    if (n % 2 != 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "the number of string args must be even; got {}", n);
    std::vector<String> ks;
    std::vector<String> vs;
    for (size_t i = 0; i < n; i += 2)
    {
        ks.push_back(getString(args[from + i], static_cast<int>(i)));
        vs.push_back(getString(args[from + i + 1], static_cast<int>(i + 1)));
    }
    return {std::move(ks), std::move(vs)};
}

/// `getDstValue`: the value of `dst_label`, adding the label with an empty value if it doesn't exist.
/// ponytail: Go reuses a tag slot left over by an earlier removal from the same name, so its new value can start
/// with that slot's stale bytes (visible to `label_uppercase`, `label_map` and `label_join` reading their own
/// destination); a new slot here always starts empty.
String & getDstValue(MetricName & mn, std::string_view dst_label)
{
    if (dst_label == "__name__")
        return mn.metric_group;
    for (auto & tag : mn.tags)
    {
        if (tag.key == dst_label)
            return tag.value;
    }
    mn.tags.push_back(Tag{String{dst_label}, String{}});
    return mn.tags.back().value;
}

TimeseriesList transformLabelSet(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 1);
    auto [dst_labels, dst_values] = getStringPairs(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & mn = ts->metric_name;
        for (size_t i = 0; i < dst_labels.size(); ++i)
        {
            const String & value = dst_values[i];
            getDstValue(mn, dst_labels[i]) = value;
            if (value.empty())
                mn.removeTag(dst_labels[i]);
        }
    }
    return rvs;
}

TimeseriesList transformLabelValueFunc(TransformFuncArg & tfa, String (*f)(std::string_view))
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 2);
    std::vector<String> labels = getStringArgsFrom(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & mn = ts->metric_name;
        for (const auto & label : labels)
        {
            String & dst_value = getDstValue(mn, label);
            dst_value = f(dst_value);
            if (dst_value.empty())
                mn.removeTag(label);
        }
    }
    return rvs;
}

TimeseriesList transformLabelUppercase(TransformFuncArg & tfa)
{
    return transformLabelValueFunc(tfa, GoCompat::toUpper);
}

TimeseriesList transformLabelLowercase(TransformFuncArg & tfa)
{
    return transformLabelValueFunc(tfa, GoCompat::toLower);
}

TimeseriesList transformLabelMap(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 2);
    String label = getString(args[1], 1);
    auto [src_values, dst_values] = getStringPairs(args, 2);
    std::unordered_map<String, String> m;
    for (size_t i = 0; i < src_values.size(); ++i)
        m[src_values[i]] = dst_values[i];
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & mn = ts->metric_name;
        String & dst_value = getDstValue(mn, label);
        auto it = m.find(dst_value);
        if (it != m.end())
            dst_value = it->second;
        if (dst_value.empty())
            mn.removeTag(label);
    }
    return rvs;
}

TimeseriesList transformDropCommonLabels(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 1);
    TimeseriesList rvs = args[0];
    for (size_t i = 1; i < args.size(); ++i)
        rvs.insert(rvs.end(), args[i].begin(), args[i].end());

    OrderedGroups<std::unordered_map<String, size_t>> m;
    auto count_label = [&](const String & name, const String & value) { ++m[name][value]; };
    for (const auto & ts : rvs)
    {
        count_label("__name__", ts->metric_name.metric_group);
        for (const auto & tag : ts->metric_name.tags)
            count_label(tag.key, tag.value);
    }
    for (const auto & [label_name, x] : m.items)
    {
        for (const auto & [_, count] : x)
        {
            if (count != rvs.size())
                continue;
            for (auto & ts : rvs)
                ts->metric_name.removeTag(label_name);
        }
    }
    return rvs;
}

TimeseriesList transformDropEmptySeries(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    return removeEmptySeries(args[0]);
}

TimeseriesList transformLabelCopyExt(TransformFuncArg & tfa, bool remove_src_labels)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 1);
    auto [src_labels, dst_labels] = getStringPairs(args, 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & mn = ts->metric_name;
        for (size_t i = 0; i < src_labels.size(); ++i)
        {
            const String & src_label = src_labels[i];
            const String & dst_label = dst_labels[i];
            String value{mn.getTagValueOrEmpty(src_label)};
            if (value.empty())
            {
                /// Do not remove destination label if the source label doesn't exist.
                continue;
            }
            getDstValue(mn, dst_label) = value;
            if (remove_src_labels && src_label != dst_label)
                mn.removeTag(src_label);
        }
    }
    return rvs;
}

TimeseriesList transformLabelCopy(TransformFuncArg & tfa)
{
    return transformLabelCopyExt(tfa, false);
}

TimeseriesList transformLabelMove(TransformFuncArg & tfa)
{
    return transformLabelCopyExt(tfa, true);
}

TimeseriesList transformLabelJoin(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectAtLeastArgs(args, 3);
    String dst_label = getString(args[1], 1);
    String separator = getString(args[2], 2);
    std::vector<String> src_labels = getStringArgsFrom(args, 3);

    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        auto & mn = ts->metric_name;
        /// As in Go, the destination is looked up (and added if missing) before the source labels are read.
        getDstValue(mn, dst_label);
        String b;
        for (size_t j = 0; j < src_labels.size(); ++j)
        {
            b += mn.getTagValueOrEmpty(src_labels[j]);
            if (j + 1 < src_labels.size())
                b += separator;
        }
        bool empty = b.empty();
        getDstValue(mn, dst_label) = std::move(b);
        if (empty)
            mn.removeTag(dst_label);
    }
    return rvs;
}

TimeseriesList labelReplace(TimeseriesList & tss, const String & src_label, const Regexp & r, const String & dst_label, const String & replacement)
{
    for (auto & ts : tss)
    {
        auto & mn = ts->metric_name;
        String src_value{mn.getTagValueOrEmpty(src_label)};
        if (!r.match(src_value))
            continue;
        String b = r.replaceAll(src_value, replacement);
        bool empty = b.empty();
        getDstValue(mn, dst_label) = std::move(b);
        if (empty)
            mn.removeTag(dst_label);
    }
    return tss;
}

TimeseriesList transformLabelTransform(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 4);
    String label = getString(args[1], 1);
    String regex = getString(args[2], 2);
    String replacement = getString(args[3], 3);
    Regexp r = compileRegexp(regex);
    return labelReplace(args[0], label, r, label, replacement);
}

TimeseriesList transformLabelReplace(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 5);
    String dst_label = getString(args[1], 1);
    String replacement = getString(args[2], 2);
    String src_label = getString(args[3], 3);
    String regex = getString(args[4], 4);
    Regexp r = compileRegexpAnchored(regex);
    return labelReplace(args[0], src_label, r, dst_label, replacement);
}

bool hasIdenticalLabelValues(const MetricName & mn, const std::vector<String> & label_names)
{
    if (label_names.size() < 2)
        return true;
    std::string_view label_value = mn.getTagValueOrEmpty(label_names[0]);
    for (size_t i = 1; i < label_names.size(); ++i)
    {
        if (label_value != mn.getTagValueOrEmpty(label_names[i]))
            return false;
    }
    return true;
}

TimeseriesList transformLabelsEqual(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() < 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want at least 3", args.size());
    std::vector<String> label_names = getStringArgsFrom(args, 1);
    TimeseriesList rvs;
    for (auto & ts : args[0])
    {
        if (hasIdenticalLabelValues(ts->metric_name, label_names))
            rvs.push_back(ts);
    }
    return rvs;
}

TimeseriesList transformLabelValue(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 2);
    String label_name = getString(args[1], 1);
    TimeseriesList & rvs = args[0];
    for (auto & ts : rvs)
    {
        ts->metric_name.resetMetricGroup();
        auto parsed = parseFloat(ts->metric_name.getTagValueOrEmpty(label_name));
        Float64 v = parsed.ok ? parsed.value : nan;
        for (auto & v_orig : ts->values)
        {
            if (!isNaN(v_orig))
                v_orig = v;
        }
    }
    /// Do not remove timeseries with only NaN values, so `default` could be applied to them.
    return rvs;
}

TimeseriesList transformLabelMatchExt(TransformFuncArg & tfa, bool keep_matching)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 3);
    String label_name = getString(args[1], 1);
    String label_re = getString(args[2], 2);
    Regexp r = compileRegexpAnchored(label_re);
    TimeseriesList rvs;
    for (auto & ts : args[0])
    {
        if (r.match(ts->metric_name.getTagValueOrEmpty(label_name)) == keep_matching)
            rvs.push_back(ts);
    }
    return rvs;
}

TimeseriesList transformLabelMatch(TransformFuncArg & tfa)
{
    return transformLabelMatchExt(tfa, true);
}

TimeseriesList transformLabelMismatch(TransformFuncArg & tfa)
{
    return transformLabelMatchExt(tfa, false);
}

TimeseriesList transformLabelGraphiteGroup(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() < 2)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args: {}; want at least 2 args", args.size());
    std::vector<Int64> group_ids;
    for (size_t i = 1; i < args.size(); ++i)
        group_ids.push_back(getIntNumber(args[i], static_cast<int>(i)));

    for (auto & ts : args[0])
    {
        /// Go splits the metric name into sub-slices of its bytes and appends the result to `MetricGroup[:0]`, i.e. into
        /// the same bytes, so a group read after an earlier write sees the written bytes. This is reproduced here.
        /// ponytail: assumes `cap(MetricGroup) == len(MetricGroup)`, as for names copied by `MetricName.CopyFrom`.
        String & metric_group = ts->metric_name.metric_group;
        String old = metric_group;
        std::vector<std::pair<size_t, size_t>> groups;
        size_t start = 0;
        while (true)
        {
            size_t dot = old.find('.', start);
            if (dot == String::npos)
            {
                groups.emplace_back(start, old.size() - start);
                break;
            }
            groups.emplace_back(start, dot - start);
            start = dot + 1;
        }

        const size_t capacity = old.size();
        size_t len = 0;
        bool reallocated = false;
        String fresh;
        auto append = [&](const char * src, size_t n)
        {
            if (!reallocated && len + n <= capacity)
            {
                std::memmove(old.data() + len, src, n);
                len += n;
                return;
            }
            if (!reallocated)
            {
                fresh.assign(old.data(), len);
                reallocated = true;
            }
            fresh.append(src, n);
        };
        for (size_t j = 0; j < group_ids.size(); ++j)
        {
            Int64 group_id = group_ids[j];
            if (group_id >= 0 && static_cast<size_t>(group_id) < groups.size())
                append(old.data() + groups[group_id].first, groups[group_id].second);
            if (j + 1 < group_ids.size())
                append(".", 1);
        }
        metric_group = reallocated ? std::move(fresh) : old.substr(0, len);
    }
    return args[0];
}

TimeseriesList transformLimitOffset(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 3);
    Int64 limit = getIntNumber(args[0], 0);
    if (limit < 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "limit must not be negative; got {}", limit);
    Int64 offset = getIntNumber(args[1], 1);
    if (offset < 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "offset must not be negative; got {}", offset);
    /// removeEmptySeries so offset will be calculated after empty series were filtered out.
    TimeseriesList rvs = removeEmptySeries(args[2]);
    if (rvs.size() >= static_cast<size_t>(offset))
        rvs.erase(rvs.begin(), rvs.begin() + offset);
    else
        rvs.clear();
    if (rvs.size() > static_cast<size_t>(limit))
        rvs.resize(static_cast<size_t>(limit));
    return rvs;
}

TimeseriesList transformRound(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    if (args.size() != 1 && args.size() != 2)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args: {}; want 1 or 2", args.size());
    TimeseriesList nearest_arg;
    if (args.size() == 1)
        nearest_arg = evalNumber(*tfa.ec, 1);
    else
        nearest_arg = args[1];
    auto nearest = getScalar(nearest_arg, 1);
    return doTransformValues(
        args[0],
        [&](Values & values)
        {
            Float64 n_prev = 0;
            Float64 p10 = 0;
            for (size_t i = 0; i < values.size(); ++i)
            {
                Float64 v = values[i];
                Float64 n = nearest[i];
                if (n != n_prev)
                {
                    n_prev = n;
                    Int16 e = Decimal::fromFloat(n).second;
                    /// Go negates `e` as an `int16`.
                    p10 = GoCompat::pow10(static_cast<Int16>(-static_cast<Int32>(e)));
                }
                v += 0.5 * GoCompat::copysign(n, v);
                v -= GoCompat::mod(v, n);
                v = GoCompat::modf(v * p10).first;
                values[i] = v / p10;
            }
        },
        *tfa.fe);
}

TimeseriesList transformSgn(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    return doTransformValues(
        args[0],
        [](Values & values)
        {
            for (auto & v : values)
            {
                Float64 sign = 0;
                if (v < 0)
                    sign = -1;
                else if (v > 0)
                    sign = 1;
                v = sign;
            }
        },
        *tfa.fe);
}

TimeseriesList transformScalar(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);

    /// Verify whether the arg is a string. Then try converting the string to number.
    if (const auto * se = tfa.fe->args[0]->as<StringExpr>())
    {
        auto parsed = parseFloat(se->s);
        return evalNumber(*tfa.ec, parsed.ok ? parsed.value : nan);
    }

    /// The arg isn't a string. Extract scalar from it.
    TimeseriesList & arg = args[0];
    if (arg.size() != 1)
        return evalNumber(*tfa.ec, nan);
    arg[0]->metric_name.reset();
    return arg;
}

TransformFunc newTransformFuncSortByLabel(bool is_desc)
{
    return [is_desc](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        if (args.size() < 2)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "expecting at least 2 args; got {} args", args.size());
        std::vector<String> labels;
        for (size_t i = 1; i < args.size(); ++i)
        {
            /// Go passes 1 as the argument number for every label.
            labels.push_back(getString(args[i], 1));
        }
        TimeseriesList & rvs = args[0];
        GoCompat::sortSliceStable(
            rvs.begin(),
            rvs.end(),
            [&](const TimeseriesPtr & x, const TimeseriesPtr & y)
            {
                for (const auto & label : labels)
                {
                    std::string_view a = x->metric_name.getTagValueOrEmpty(label);
                    std::string_view b = y->metric_name.getTagValueOrEmpty(label);
                    if (a == b)
                        continue;
                    if (is_desc)
                        return b < a;
                    return a < b;
                }
                return false;
            });
        return rvs;
    };
}

bool isDecimalChar(char ch)
{
    return ch >= '0' && ch <= '9';
}

std::string_view getNumPrefix(std::string_view s)
{
    size_t i = 0;
    if (!s.empty() && (s[0] == '-' || s[0] == '+'))
        ++i;
    bool has_num = false;
    bool has_dot = false;
    while (i < s.size())
    {
        if (!isDecimalChar(s[i]))
        {
            if (!has_dot && s[i] == '.')
            {
                has_dot = true;
                ++i;
                continue;
            }
            if (!has_num)
                return {};
            return s.substr(0, i);
        }
        has_num = true;
        ++i;
    }
    if (!has_num)
        return {};
    return s;
}

std::string_view getNonNumPrefix(std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        if (isDecimalChar(s[i]))
            return s.substr(0, i);
        ++i;
    }
    return s;
}

Float64 mustParseNum(std::string_view s)
{
    auto parsed = parseFloat(s);
    if (parsed.ok || parsed.range_error)
        return parsed.value;
    throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected error when parsing the number {}", quote(s));
}

bool numericLess(std::string_view a, std::string_view b)
{
    while (true)
    {
        if (b.empty())
            return false;
        if (a.empty())
            return true;
        std::string_view a_prefix = getNumPrefix(a);
        std::string_view b_prefix = getNumPrefix(b);
        a = a.substr(a_prefix.size());
        b = b.substr(b_prefix.size());
        if (!a_prefix.empty() || !b_prefix.empty())
        {
            if (a_prefix.empty())
                return false;
            if (b_prefix.empty())
                return true;
            Float64 a_num = mustParseNum(a_prefix);
            Float64 b_num = mustParseNum(b_prefix);
            if (a_num != b_num)
                return a_num < b_num;
        }
        a_prefix = getNonNumPrefix(a);
        b_prefix = getNonNumPrefix(b);
        a = a.substr(a_prefix.size());
        b = b.substr(b_prefix.size());
        if (a_prefix != b_prefix)
            return a_prefix < b_prefix;
    }
}

TransformFunc newTransformFuncNumericSort(bool is_desc)
{
    return [is_desc](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        if (args.size() < 2)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "expecting at least 2 args; got {} args", args.size());
        std::vector<String> labels = getStringArgsFrom(args, 1);
        TimeseriesList & rvs = args[0];
        GoCompat::sortSliceStable(
            rvs.begin(),
            rvs.end(),
            [&](const TimeseriesPtr & x, const TimeseriesPtr & y)
            {
                for (const auto & label : labels)
                {
                    std::string_view a = x->metric_name.getTagValueOrEmpty(label);
                    std::string_view b = y->metric_name.getTagValueOrEmpty(label);
                    if (a == b)
                        continue;
                    if (is_desc)
                        return numericLess(b, a);
                    return numericLess(a, b);
                }
                return false;
            });
        return rvs;
    };
}

TransformFunc newTransformFuncSort(bool is_desc)
{
    return [is_desc](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        expectTransformArgsNum(args, 1);
        TimeseriesList & rvs = args[0];
        GoCompat::sortSlice(
            rvs.begin(),
            rvs.end(),
            [is_desc](const TimeseriesPtr & x, const TimeseriesPtr & y)
            {
                const auto & a = x->values;
                const auto & b = y->values;
                ptrdiff_t n = static_cast<ptrdiff_t>(a.size()) - 1;
                while (n >= 0)
                {
                    if (!isNaN(a[n]))
                    {
                        if (isNaN(b[n]))
                            return false;
                        if (a[n] != b[n])
                            break;
                    }
                    else if (!isNaN(b[n]))
                    {
                        return true;
                    }
                    --n;
                }
                if (n < 0)
                    return false;
                if (is_desc)
                    return b[n] < a[n];
                return a[n] < b[n];
            });
        return rvs;
    };
}

Float64 transformDeg(Float64 v)
{
    return v * 180 / std::numbers::pi;
}

Float64 transformRad(Float64 v)
{
    return v * std::numbers::pi / 180;
}

enum class RandKind
{
    Float64,
    Exp,
    Norm,
};

TransformFunc newTransformRand(RandKind kind)
{
    return [kind](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        if (args.size() > 1)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want 0 or 1", args.size());
        Int64 seed = 0;
        if (args.size() == 1)
        {
            auto tmp = getScalar(args[0], 0);
            if (!tmp.empty())
                seed = GoCompat::float64ToInt64(tmp[0]);
        }
        else
        {
            seed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
        GoCompat::Rand r(seed);
        bool use_fma = useFma(tfa);
        TimeseriesList tss = evalNumber(*tfa.ec, 0);
        for (auto & v : tss[0]->values)
        {
            switch (kind)
            {
                case RandKind::Float64:
                    v = r.float64();
                    break;
                case RandKind::Exp:
                    v = r.expFloat64(use_fma);
                    break;
                case RandKind::Norm:
                    v = r.normFloat64(use_fma);
                    break;
            }
        }
        return tss;
    };
}

TimeseriesList transformPi(TransformFuncArg & tfa)
{
    expectTransformArgsNum(tfa.args, 0);
    return evalNumber(*tfa.ec, std::numbers::pi);
}

TimeseriesList transformNow(TransformFuncArg & tfa)
{
    expectTransformArgsNum(tfa.args, 0);
    Int64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return evalNumber(*tfa.ec, static_cast<Float64>(now_ns) / 1e9);
}

TransformFunc newTransformBitmap(UInt64 (*bitmap_func)(UInt64, UInt64))
{
    return [bitmap_func](TransformFuncArg & tfa) -> TimeseriesList
    {
        auto & args = tfa.args;
        expectTransformArgsNum(args, 2);
        auto ns = getScalar(args[1], 1);
        return doTransformValues(
            args[0],
            [&](Values & values)
            {
                for (size_t i = 0; i < values.size(); ++i)
                {
                    Float64 v = values[i];
                    Float64 w = ns[i];
                    Float64 result = nan;
                    if (!isNaN(v) && !isNaN(w))
                        result = GoCompat::uint64ToFloat64(bitmap_func(GoCompat::float64ToUInt64(v), GoCompat::float64ToUInt64(w)));
                    values[i] = result;
                }
            },
            *tfa.fe);
    };
}

/// `time.LoadLocation(name)`: the zone, or nullopt where Go fails. `Local` is the `vmselect` host zone.
std::optional<cctz::time_zone> loadLocation(const String & name, const EvalSettings & settings)
{
    /// `Local` is the zone of the `vmselect` host; an empty setting means UTC.
    const String & effective = name == "Local" ? settings.timezone : name;
    if (effective.empty() || effective == "UTC" || effective == "Local")
        return cctz::utc_time_zone();
    /// Go rejects these names; `cctz` would accept its own `Fixed/` and `libc:` names, which Go doesn't know.
    if (effective.find("..") != String::npos || effective[0] == '/' || effective[0] == '\\' || effective.starts_with("Fixed/")
        || effective.starts_with("libc:"))
        return std::nullopt;
    cctz::time_zone tz;
    if (!cctz::load_time_zone(effective, &tz))
        return std::nullopt;
    return tz;
}

TimeseriesList transformTimezoneOffset(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    String tz_string = getString(args[0], 0);
    auto loc = loadLocation(tz_string, *tfa.ec->settings);
    if (!loc)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "cannot load timezone {}: unknown time zone {}", quote(tz_string), tz_string);

    TimeseriesList tss = evalNumber(*tfa.ec, nan);
    auto & ts = tss[0];
    const auto & timestamps = ts->getTimestamps();
    for (size_t i = 0; i < timestamps.size(); ++i)
    {
        cctz::time_point<cctz::seconds> tp{cctz::seconds{timestamps[i] / 1000}};
        ts->values[i] = static_cast<Float64>(loc->lookup(tp).offset);
    }
    return tss;
}

TimeseriesList transformTime(TransformFuncArg & tfa)
{
    expectTransformArgsNum(tfa.args, 0);
    return evalTime(*tfa.ec);
}

TimeseriesList transformVector(TransformFuncArg & tfa)
{
    auto & args = tfa.args;
    expectTransformArgsNum(args, 1);
    return args[0];
}

TransformFunc newTransformFuncZeroArgs(Float64 (*f)(const TransformFuncArg & tfa))
{
    return [f](TransformFuncArg & tfa) -> TimeseriesList
    {
        expectTransformArgsNum(tfa.args, 0);
        return evalNumber(*tfa.ec, f(tfa));
    };
}

Float64 transformStep(const TransformFuncArg & tfa)
{
    return static_cast<Float64>(tfa.ec->step) / 1e3;
}

Float64 transformStart(const TransformFuncArg & tfa)
{
    return static_cast<Float64>(tfa.ec->start) / 1e3;
}

Float64 transformEnd(const TransformFuncArg & tfa)
{
    return static_cast<Float64>(tfa.ec->end) / 1e3;
}

const std::unordered_map<std::string_view, TransformFunc> & transformFuncs()
{
    static const std::unordered_map<std::string_view, TransformFunc> funcs = {
        {"", transformUnion}, /// empty func is a synonym to union
        {"abs", newTransformFuncOneArg(GoCompat::abs)},
        {"absent", transformAbsent},
        {"acos", newTransformFuncOneArg(GoCompat::acos)},
        {"acosh", newTransformFuncOneArg(GoCompat::acosh)},
        {"asin", newTransformFuncOneArg(GoCompat::asin)},
        {"asinh", newTransformFuncOneArg(GoCompat::asinh)},
        {"atan", newTransformFuncOneArg(GoCompat::atan)},
        {"atanh", newTransformFuncOneArg(GoCompat::atanh)},
        {"bitmap_and", newTransformBitmap([](UInt64 a, UInt64 b) { return a & b; })},
        {"bitmap_or", newTransformBitmap([](UInt64 a, UInt64 b) { return a | b; })},
        {"bitmap_xor", newTransformBitmap([](UInt64 a, UInt64 b) { return a ^ b; })},
        {"buckets_limit", transformBucketsLimit},
        {"ceil", newTransformFuncOneArg(GoCompat::ceil)},
        {"clamp", transformClamp},
        {"clamp_max", transformClampMax},
        {"clamp_min", transformClampMin},
        {"cos", newTransformFuncOneArg(GoCompat::cos)},
        {"cosh", newTransformFuncOneArg(GoCompat::cosh)},
        {"day_of_month", newTransformFuncDateTime(gotime::day)},
        {"day_of_week", newTransformFuncDateTime(gotime::weekday)},
        {"day_of_year", newTransformFuncDateTime(gotime::yearDay)},
        {"days_in_month", newTransformFuncDateTime(transformDaysInMonth)},
        {"deg", newTransformFuncOneArg(transformDeg)},
        {"drop_common_labels", transformDropCommonLabels},
        {"drop_empty_series", transformDropEmptySeries},
        {"end", newTransformFuncZeroArgs(transformEnd)},
        {"exp", newTransformFuncOneArg(GoCompat::exp)},
        {"floor", newTransformFuncOneArg(GoCompat::floor)},
        {"histogram_avg", transformHistogramAvg},
        {"histogram_fraction", transformHistogramFraction},
        {"histogram_quantile", transformHistogramQuantile},
        {"histogram_quantiles", transformHistogramQuantiles},
        {"histogram_share", transformHistogramShare},
        {"histogram_stddev", transformHistogramStddev},
        {"histogram_stdvar", transformHistogramStdvar},
        {"hour", newTransformFuncDateTime(gotime::hour)},
        {"interpolate", transformInterpolate},
        {"keep_last_value", transformKeepLastValue},
        {"keep_next_value", transformKeepNextValue},
        {"label_copy", transformLabelCopy},
        {"label_del", transformLabelDel},
        {"label_graphite_group", transformLabelGraphiteGroup},
        {"label_join", transformLabelJoin},
        {"label_keep", transformLabelKeep},
        {"label_lowercase", transformLabelLowercase},
        {"label_map", transformLabelMap},
        {"label_match", transformLabelMatch},
        {"label_mismatch", transformLabelMismatch},
        {"label_move", transformLabelMove},
        {"label_replace", transformLabelReplace},
        {"label_set", transformLabelSet},
        {"label_transform", transformLabelTransform},
        {"label_uppercase", transformLabelUppercase},
        {"label_value", transformLabelValue},
        {"limit_offset", transformLimitOffset},
        {"labels_equal", transformLabelsEqual},
        {"ln", newTransformFuncOneArg(GoCompat::log)},
        {"log2", newTransformFuncOneArg(GoCompat::log2)},
        {"log10", newTransformFuncOneArg(GoCompat::log10)},
        {"minute", newTransformFuncDateTime(gotime::minute)},
        {"month", newTransformFuncDateTime(gotime::month)},
        {"now", transformNow},
        {"pi", transformPi},
        {"prometheus_buckets", transformPrometheusBuckets},
        {"rad", newTransformFuncOneArg(transformRad)},
        {"rand", newTransformRand(RandKind::Float64)},
        {"rand_exponential", newTransformRand(RandKind::Exp)},
        {"rand_normal", newTransformRand(RandKind::Norm)},
        {"range_avg", newTransformFuncRange(runningAvg)},
        {"range_first", transformRangeFirst},
        {"range_last", transformRangeLast},
        {"range_linear_regression", transformRangeLinearRegression},
        {"range_mad", transformRangeMAD},
        {"range_max", newTransformFuncRange(runningMax)},
        {"range_min", newTransformFuncRange(runningMin)},
        {"range_normalize", transformRangeNormalize},
        {"range_quantile", transformRangeQuantile},
        {"range_stddev", transformRangeStddev},
        {"range_stdvar", transformRangeStdvar},
        {"range_sum", newTransformFuncRange(runningSum)},
        {"range_trim_outliers", transformRangeTrimOutliers},
        {"range_trim_spikes", transformRangeTrimSpikes},
        {"range_trim_zscore", transformRangeTrimZscore},
        {"range_zscore", transformRangeZscore},
        {"remove_resets", transformRemoveResets},
        {"round", transformRound},
        {"running_avg", newTransformFuncRunning(runningAvg)},
        {"running_max", newTransformFuncRunning(runningMax)},
        {"running_min", newTransformFuncRunning(runningMin)},
        {"running_sum", newTransformFuncRunning(runningSum)},
        {"scalar", transformScalar},
        {"sgn", transformSgn},
        {"sin", newTransformFuncOneArg(GoCompat::sin)},
        {"sinh", newTransformFuncOneArg(GoCompat::sinh)},
        {"smooth_exponential", transformSmoothExponential},
        {"sort", newTransformFuncSort(false)},
        {"sort_by_label", newTransformFuncSortByLabel(false)},
        {"sort_by_label_desc", newTransformFuncSortByLabel(true)},
        {"sort_by_label_numeric", newTransformFuncNumericSort(false)},
        {"sort_by_label_numeric_desc", newTransformFuncNumericSort(true)},
        {"sort_desc", newTransformFuncSort(true)},
        {"sqrt", newTransformFuncOneArg(GoCompat::sqrt)},
        {"start", newTransformFuncZeroArgs(transformStart)},
        {"step", newTransformFuncZeroArgs(transformStep)},
        {"tan", newTransformFuncOneArg(GoCompat::tan)},
        {"tanh", newTransformFuncOneArg(GoCompat::tanh)},
        {"time", transformTime},
        /// "timestamp" has been moved to rollup funcs.
        {"timezone_offset", transformTimezoneOffset},
        {"union", transformUnion},
        {"vector", transformVector},
        {"year", newTransformFuncDateTime(gotime::year)},
    };
    return funcs;
}

}


const TransformFunc * getTransformFunc(std::string_view name)
{
    const auto & funcs = transformFuncs();
    auto it = funcs.find(GoCompat::toLower(name));
    if (it == funcs.end())
        return nullptr;
    return &it->second;
}

TimeseriesList getAbsentTimeseries(const EvalConfig & ec, const Expr & arg)
{
    /// Copy tags from arg
    TimeseriesList rvs = evalNumber(ec, 1);
    auto & rv = rvs[0];
    const auto * me = arg.as<MetricExpr>();
    if (!me)
        return rvs;
    if (me->label_filterss.size() != 1)
        return rvs;
    for (const auto & lf : me->label_filterss[0])
    {
        /// `searchutil.ToTagFilterss` gives `__name__` an empty key, which is skipped here.
        if (lf.label == "__name__")
            continue;
        if (lf.is_regexp || lf.is_negative)
            continue;
        rv->metric_name.addTag(lf.label, lf.value);
    }
    return rvs;
}

TimeseriesList copyTimeseriesMetricNames(const TimeseriesList & tss, bool make_copy)
{
    if (!make_copy)
        return tss;
    TimeseriesList rvs;
    rvs.reserve(tss.size());
    for (const auto & src : tss)
        rvs.push_back(copyTimeseriesMetricNames(*src));
    return rvs;
}

void expectTransformArgsNum(const std::vector<TimeseriesList> & args, size_t expected_num)
{
    if (args.size() == expected_num)
        return;
    throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want {}", args.size(), expected_num);
}

std::span<const Float64> skipTrailingNaNs(std::span<const Float64> values)
{
    return values.subspan(0, skipTrailingNaNsSize(values));
}

TimeseriesList vmrangeBucketsToLE(TimeseriesList tss)
{
    TimeseriesList rvs;
    rvs.reserve(tss.size());

    /// Group timeseries by MetricGroup+tags excluding `vmrange` tag.
    struct X
    {
        String start_str;
        String end_str;
        Float64 start = 0;
        Float64 end = 0;
        TimeseriesPtr ts;
    };
    OrderedGroups<std::vector<X>> m;
    for (auto & ts : tss)
    {
        String vmrange{ts->metric_name.getTagValueOrEmpty("vmrange")};
        if (vmrange.empty())
        {
            if (!ts->metric_name.getTagValueOrEmpty("le").empty())
            {
                /// Keep Prometheus-compatible buckets.
                rvs.push_back(ts);
            }
            continue;
        }
        size_t n = vmrange.find("...");
        if (n == String::npos)
            continue;
        String start_str = vmrange.substr(0, n);
        auto start = parseFloat(start_str);
        if (!start.ok)
            continue;
        String end_str = vmrange.substr(n + 3);
        auto end = parseFloat(end_str);
        if (!end.ok)
            continue;
        ts->metric_name.removeTag("le");
        ts->metric_name.removeTag("vmrange");
        m[marshalMetricNameSorted(ts->metric_name)].push_back(X{start_str, end_str, start.value, end.value, ts});
    }

    /// Convert `vmrange` label in each group of time series to `le` label.
    auto copy_ts = [](const Timeseries & src, const String & le_str)
    {
        TimeseriesPtr ts = copyTimeseriesShallowTimestamps(src);
        for (auto & v : ts->values)
            v = 0;
        ts->metric_name.removeTag("le");
        ts->metric_name.addTag("le", le_str);
        return ts;
    };
    auto is_zero_ts = [](const Timeseries & ts)
    {
        for (Float64 v : ts.values)
        {
            if (v > 0)
                return false;
        }
        return true;
    };
    for (auto & [_, xss] : m.items)
    {
        GoCompat::sortSlice(xss.begin(), xss.end(), [](const X & a, const X & b) { return a.end < b.end; });
        std::vector<X> xss_new;
        xss_new.reserve(xss.size() + 2);
        X xs_prev;
        std::unordered_map<String, TimeseriesPtr> uniq_ts;
        for (const auto & xs : xss)
        {
            const TimeseriesPtr & ts = xs.ts;
            if (is_zero_ts(*ts))
            {
                /// Skip buckets with zero values - they will be merged into a single bucket when the next non-zero
                /// bucket appears. Do not store xs in xs_prev in order to properly create `le` time series for zero buckets.
                continue;
            }
            if (xs.start != xs_prev.end)
            {
                /// There is a gap between the previous bucket and the current bucket or the previous bucket is skipped
                /// because it was zero. Fill it with a time series with le=xs.start.
                if (!uniq_ts.contains(xs.start_str))
                {
                    uniq_ts[xs.start_str] = xs.ts;
                    X gap;
                    gap.end_str = xs.start_str;
                    gap.end = xs.start;
                    gap.ts = copy_ts(*ts, xs.start_str);
                    xss_new.push_back(std::move(gap));
                }
            }
            /// Convert the current time series to a time series with le=xs.end
            ts->metric_name.addTag("le", xs.end_str);
            auto prev_it = uniq_ts.find(xs.end_str);
            if (prev_it != uniq_ts.end())
            {
                /// The end of the current bucket is not unique, need to merge it with the existing bucket.
                mergeNonOverlappingTimeseries(*prev_it->second, *xs.ts);
            }
            else
            {
                xss_new.push_back(xs);
                uniq_ts[xs.end_str] = xs.ts;
            }
            xs_prev = xs;
        }
        if (xs_prev.ts && !GoCompat::isInf(xs_prev.end, 1) && !is_zero_ts(*xs_prev.ts))
        {
            X last;
            last.end_str = "+Inf";
            last.end = inf;
            last.ts = copy_ts(*xs_prev.ts, "+Inf");
            xss_new.push_back(std::move(last));
        }
        if (xss_new.empty())
            continue;
        for (size_t i = 0; i < xss_new[0].ts->values.size(); ++i)
        {
            Float64 count = 0;
            for (auto & xs : xss_new)
            {
                Float64 v = xs.ts->values[i];
                if (!isNaN(v) && v > 0)
                    count += v;
                xs.ts->values[i] = count;
            }
        }
        for (auto & xs : xss_new)
            rvs.push_back(xs.ts);
    }
    return rvs;
}

}

}
