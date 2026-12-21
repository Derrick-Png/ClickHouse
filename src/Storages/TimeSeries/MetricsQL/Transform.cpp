/// Ported from VictoriaMetrics `app/vmselect/promql/transform.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster + the 1.148.x fixes listed in docs (#11823: `running_avg`/`range_avg` count only non-NaN values;
/// #11423: `sort_by_label_numeric` with numbers too large for `float64`; #11561: negative `limit_offset` arguments).
/// The calendar code is ported from the Go standard library `time/time.go`, and `Regexp::replaceAll` from `regexp/regexp.go`
/// (BSD-3-Clause), Go 1.26.

#include <Storages/TimeSeries/MetricsQL/Common.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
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
}

namespace MetricsQL
{

namespace
{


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


/// The calendar computations of Go's `time` package for `time.Unix(sec, 0).UTC()`, with Go's integer wraparound,
/// so that the results match Go for any `int64` input.
namespace gotime
{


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


/// `skipTrailingNaNs`: the number of values up to the last non-NaN one.
size_t skipTrailingNaNsSize(std::span<const Float64> values)
{
    size_t n = values.size();
    while (n > 0 && isNaN(values[n - 1]))
        --n;
    return n;
}


const std::unordered_map<std::string_view, TransformFunc> & transformFuncs()
{
    static const std::unordered_map<std::string_view, TransformFunc> funcs = {
        /// "timestamp" has been moved to rollup funcs.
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
