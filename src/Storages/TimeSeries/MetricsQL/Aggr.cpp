/// Ported from VictoriaMetrics `app/vmselect/promql/aggr.go` and `github.com/VictoriaMetrics/metrics/histogram.go`
/// (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Storages/TimeSeries/MetricsQL/Aggr.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wused-but-marked-unused"
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <limits>
#include <unordered_map>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
    extern const int TOO_MANY_ROWS;
}

namespace MetricsQL
{

namespace
{

/// `func(tss []*timeseries, modifier *metricsql.ModifierExpr) []*timeseries` in `aggrFuncExt`.
using AggrFuncExtFunc = std::function<TimeseriesList(TimeseriesList & tss, const ModifierExpr & modifier)>;

void append(TimeseriesList & dst, const TimeseriesList & src)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

TimeseriesList first(const TimeseriesList & tss)
{
    return {tss[0]};
}

TimeseriesList getAggrTimeseries(const std::vector<TimeseriesList> & args)
{
    if (args.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "expecting at least one arg");
    TimeseriesList tss = args[0];
    for (size_t i = 1; i < args.size(); ++i)
        append(tss, args[i]);
    return tss;
}

/// `aggrPrepareSeries`: the series grouped by their names without the grouping tags, in the order of the groups'
/// first series (VictoriaMetrics returns a Go map, whose order is random).
InsertionOrderedMap<TimeseriesList>
aggrPrepareSeries(const TimeseriesList & arg_orig_input, const ModifierExpr & modifier, Int64 max_series, bool keep_original)
{
    /// Remove empty time series, e.g. series with all NaN samples, since such series are ignored by aggregate functions.
    TimeseriesList arg_orig = removeEmptySeries(arg_orig_input);
    TimeseriesList arg = copyTimeseriesMetricNames(arg_orig, keep_original);

    /// Perform grouping.
    InsertionOrderedMap<TimeseriesList> m;
    for (size_t i = 0; i < arg.size(); ++i)
    {
        TimeseriesPtr ts = arg[i];
        removeGroupTags(ts->metric_name, modifier);
        String key = marshalMetricNameSorted(ts->metric_name);
        if (keep_original)
            ts = arg_orig[i];
        if (!m.contains(key) && max_series > 0 && m.size() >= static_cast<size_t>(max_series))
        {
            /// We already reached time series limit after grouping. Skip other time series.
            continue;
        }
        m[key].push_back(ts);
    }
    return m;
}

TimeseriesList aggrFuncExt(
    const AggrFuncExtFunc & afe, const TimeseriesList & arg_orig, const ModifierExpr & modifier, Int64 max_series, bool keep_original)
{
    auto m = aggrPrepareSeries(arg_orig, modifier, max_series, keep_original);
    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, tss] : m)
        append(rvs, afe(tss, modifier));
    return rvs;
}

AggrFunc newAggrFunc(TimeseriesList (*afe)(TimeseriesList & tss))
{
    return [afe](AggrFuncArg & afa)
    {
        TimeseriesList tss = getAggrTimeseries(afa.args);
        return aggrFuncExt([afe](TimeseriesList & group, const ModifierExpr &) { return afe(group); }, tss, afa.ae->modifier, afa.ae->limit, false);
    };
}

bool useFma(const AggrFuncArg & afa)
{
    return afa.ec->settings->exp_with_fma;
}


/// `metrics.Histogram` from `github.com/VictoriaMetrics/metrics`: a histogram for non-negative values with buckets
/// named by their `vmrange` label.
class MetricsHistogram
{
public:
    static constexpr int e10_min = -9;
    static constexpr int e10_max = 18;
    static constexpr int buckets_per_decimal = 18;
    static constexpr int decimal_buckets_count = e10_max - e10_min;
    static constexpr int buckets_count = decimal_buckets_count * buckets_per_decimal;

    void reset()
    {
        buckets.fill(0);
        lower = 0;
        upper = 0;
    }

    /// `Update`: negative values and NaNs are ignored.
    void update(Float64 v)
    {
        if (GoCompat::isNaN(v) || v < 0)
            return;
        Float64 bucket_idx = (GoCompat::log10(v) - e10_min) * buckets_per_decimal;
        if (bucket_idx < 0)
        {
            ++lower;
        }
        else if (bucket_idx >= buckets_count)
        {
            ++upper;
        }
        else
        {
            UInt64 idx = GoCompat::float64ToUInt64(bucket_idx);
            if (bucket_idx == GoCompat::uint64ToFloat64(idx) && idx > 0)
            {
                /// Edge case for 10^n values, which must go to the lower bucket
                /// according to Prometheus logic for `le`-based histograms.
                --idx;
            }
            ++buckets[idx];
        }
    }

    /// `VisitNonZeroBuckets`. `use_fma` is for the bucket bounds, which Go computes with `math.Pow`.
    template <typename F>
    void visitNonZeroBuckets(bool use_fma, F && f) const
    {
        if (lower > 0)
            f(lowerBucketRange(), lower);
        const auto & ranges = bucketRanges(use_fma);
        for (int i = 0; i < buckets_count; ++i)
        {
            if (buckets[i] > 0)
                f(ranges[i], buckets[i]);
        }
        if (upper > 0)
            f(upperBucketRange(), upper);
    }

private:
    std::array<UInt64, buckets_count> buckets{};
    UInt64 lower = 0;
    UInt64 upper = 0;

    static String formatE3(Float64 v) { return GoCompat::formatFloat(v, 'e', 3); }

    static const String & lowerBucketRange()
    {
        static const String s = "0..." + formatE3(GoCompat::pow10(e10_min));
        return s;
    }

    static const String & upperBucketRange()
    {
        static const String s = formatE3(GoCompat::pow10(e10_max)) + "...+Inf";
        return s;
    }

    static std::vector<String> makeBucketRanges(bool use_fma)
    {
        Float64 bucket_multiplier = GoCompat::pow(10, 1.0 / buckets_per_decimal, use_fma);
        std::vector<String> ranges(buckets_count);
        Float64 v = GoCompat::pow10(e10_min);
        String start = formatE3(v);
        for (int i = 0; i < buckets_count; ++i)
        {
            v *= bucket_multiplier;
            String end = formatE3(v);
            ranges[i] = start + "..." + end;
            start = std::move(end);
        }
        return ranges;
    }

    static const std::vector<String> & bucketRanges(bool use_fma)
    {
        static const std::vector<String> ranges_fma = makeBucketRanges(true);
        static const std::vector<String> ranges_no_fma = makeBucketRanges(false);
        return use_fma ? ranges_fma : ranges_no_fma;
    }
};


TimeseriesList aggrFuncAny(AggrFuncArg & afa)
{
    TimeseriesList tss = getAggrTimeseries(afa.args);
    /// Only a single time series per group must be returned.
    Int64 limit = std::min<Int64>(afa.ae->limit, 1);
    return aggrFuncExt([](TimeseriesList & group, const ModifierExpr &) { return first(group); }, tss, afa.ae->modifier, limit, true);
}

TimeseriesList aggrFuncGroup(TimeseriesList & tss)
{
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 v = nan;
        for (const auto & ts : tss)
        {
            if (GoCompat::isNaN(ts->values[i]))
                continue;
            v = 1;
        }
        dst.values[i] = v;
    }
    return first(tss);
}

TimeseriesList aggrFuncSum(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - nothing to sum.
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 sum = 0;
        int count = 0;
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            sum += v;
            ++count;
        }
        if (count == 0)
            sum = nan;
        dst.values[i] = sum;
    }
    return first(tss);
}

TimeseriesList aggrFuncSum2(TimeseriesList & tss)
{
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 sum2 = 0;
        int count = 0;
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            sum2 += v * v;
            ++count;
        }
        if (count == 0)
            sum2 = nan;
        dst.values[i] = sum2;
    }
    return first(tss);
}

TimeseriesList aggrFuncGeomean(TimeseriesList & tss, bool use_fma)
{
    if (tss.size() == 1)
    {
        /// Fast path - nothing to geomean.
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 p = 1.0;
        int count = 0;
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            p *= v;
            ++count;
        }
        if (count == 0)
            p = nan;
        dst.values[i] = GoCompat::pow(p, 1 / static_cast<Float64>(count), use_fma);
    }
    return first(tss);
}

TimeseriesList aggrFuncHistogram(TimeseriesList & tss, bool use_fma)
{
    MetricsHistogram h;
    /// VictoriaMetrics collects the buckets in a Go map; `vmrangeBucketsToLE` orders them afterwards.
    InsertionOrderedMap<TimeseriesPtr> m;
    for (size_t i = 0; i < tss[0]->values.size(); ++i)
    {
        h.reset();
        for (const auto & ts : tss)
            h.update(ts->values[i]);
        h.visitNonZeroBuckets(
            use_fma,
            [&](const String & vmrange, UInt64 count)
            {
                TimeseriesPtr & ts = m[vmrange];
                if (!ts)
                {
                    ts = copyTimeseriesShallowTimestamps(*tss[0]);
                    ts->metric_name.removeTag("vmrange");
                    ts->metric_name.addTag("vmrange", vmrange);
                    std::fill(ts->values.begin(), ts->values.end(), 0);
                }
                ts->values[i] = GoCompat::uint64ToFloat64(count);
            });
    }
    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, ts] : m)
        rvs.push_back(ts);
    return vmrangeBucketsToLE(std::move(rvs));
}

TimeseriesList aggrFuncMin(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - nothing to min.
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 min_v = dst.values[i];
        for (const auto & ts : tss)
        {
            if (GoCompat::isNaN(min_v) || ts->values[i] < min_v)
                min_v = ts->values[i];
        }
        dst.values[i] = min_v;
    }
    return first(tss);
}

TimeseriesList aggrFuncMax(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - nothing to max.
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        Float64 max_v = dst.values[i];
        for (const auto & ts : tss)
        {
            if (GoCompat::isNaN(max_v) || ts->values[i] > max_v)
                max_v = ts->values[i];
        }
        dst.values[i] = max_v;
    }
    return first(tss);
}

TimeseriesList aggrFuncAvg(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - nothing to avg.
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        /// Do not use `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation,
        /// since it is slower and has no obvious benefits in increased precision.
        Float64 sum = 0;
        int count = 0;
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            ++count;
            sum += v;
        }
        Float64 avg = nan;
        if (count > 0)
            avg = sum / static_cast<Float64>(count);
        dst.values[i] = avg;
    }
    return first(tss);
}

/// Stdvar and stddev over a single time series are zero.
void zeroNonNaNs(std::vector<Float64> & values)
{
    for (auto & v : values)
    {
        if (!GoCompat::isNaN(v))
            v = 0;
    }
}

TimeseriesList aggrFuncStdvar(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - stdvar over a single time series is zero.
        zeroNonNaNs(tss[0]->values);
        return tss;
    }
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        /// See `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation
        Float64 avg = 0;
        Float64 count = 0;
        Float64 q = 0;
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            ++count;
            Float64 avg_new = avg + (v - avg) / count;
            q += (v - avg) * (v - avg_new);
            avg = avg_new;
        }
        if (count == 0)
            q = nan;
        dst.values[i] = q / count;
    }
    return first(tss);
}

TimeseriesList aggrFuncStddev(TimeseriesList & tss)
{
    if (tss.size() == 1)
    {
        /// Fast path - stddev over a single time series is zero.
        zeroNonNaNs(tss[0]->values);
        return tss;
    }
    TimeseriesList rvs = aggrFuncStdvar(tss);
    for (auto & v : rvs[0]->values)
        v = GoCompat::sqrt(v);
    return rvs;
}

TimeseriesList aggrFuncCount(TimeseriesList & tss)
{
    auto & dst = *tss[0];
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        int count = 0;
        for (const auto & ts : tss)
        {
            if (GoCompat::isNaN(ts->values[i]))
                continue;
            ++count;
        }
        Float64 v = static_cast<Float64>(count);
        if (count == 0)
            v = nan;
        dst.values[i] = v;
    }
    return first(tss);
}

TimeseriesList aggrFuncDistinct(TimeseriesList & tss)
{
    auto & dst = *tss[0];
    std::vector<Float64> values;
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        /// Go counts the keys of a `map[float64]struct{}`: values equal by `==`, so `-0` and `0` are one key.
        values.clear();
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (GoCompat::isNaN(v))
                continue;
            values.push_back(v);
        }
        std::sort(values.begin(), values.end());
        size_t distinct = 0;
        for (size_t j = 0; j < values.size(); ++j)
        {
            if (j == 0 || values[j] != values[j - 1])
                ++distinct;
        }
        Float64 n = static_cast<Float64>(distinct);
        if (distinct == 0)
            n = nan;
        dst.values[i] = n;
    }
    return first(tss);
}

TimeseriesList aggrFuncMode(TimeseriesList & tss)
{
    auto & dst = *tss[0];
    std::vector<Float64> a;
    a.reserve(tss.size());
    for (size_t i = 0; i < dst.values.size(); ++i)
    {
        a.clear();
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (!GoCompat::isNaN(v))
                a.push_back(v);
        }
        dst.values[i] = modeNoNaNs(nan, a);
    }
    return first(tss);
}

TimeseriesList aggrFuncShare(AggrFuncArg & afa)
{
    TimeseriesList tss = getAggrTimeseries(afa.args);
    auto afe = [](TimeseriesList & group, const ModifierExpr &)
    {
        for (size_t i = 0; i < group[0]->values.size(); ++i)
        {
            /// Calculate sum for non-negative points at position i.
            Float64 sum = 0;
            for (const auto & ts : group)
            {
                Float64 v = ts->values[i];
                if (GoCompat::isNaN(v) || v < 0)
                    continue;
                sum += v;
            }
            /// Divide every non-negative value at position i by sum in order to get its' share.
            for (const auto & ts : group)
            {
                Float64 v = ts->values[i];
                if (GoCompat::isNaN(v) || v < 0)
                    ts->values[i] = nan;
                else
                    ts->values[i] = v / sum;
            }
        }
        return group;
    };
    return aggrFuncExt(afe, tss, afa.ae->modifier, afa.ae->limit, true);
}

TimeseriesList aggrFuncZScore(AggrFuncArg & afa)
{
    TimeseriesList tss = getAggrTimeseries(afa.args);
    auto afe = [](TimeseriesList & group, const ModifierExpr &)
    {
        for (size_t i = 0; i < group[0]->values.size(); ++i)
        {
            /// Calculate avg and stddev for tss points at position i.
            /// See `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation
            Float64 avg = 0;
            Float64 count = 0;
            Float64 q = 0;
            for (const auto & ts : group)
            {
                Float64 v = ts->values[i];
                if (GoCompat::isNaN(v))
                    continue;
                ++count;
                Float64 avg_new = avg + (v - avg) / count;
                q += (v - avg) * (v - avg_new);
                avg = avg_new;
            }
            if (count == 0)
            {
                /// Cannot calculate z-score for NaN points.
                continue;
            }

            /// Calculate z-score for tss points at position i.
            /// See https://en.wikipedia.org/wiki/Standard_score
            Float64 stddev_value = GoCompat::sqrt(q / count);
            for (const auto & ts : group)
            {
                Float64 v = ts->values[i];
                if (GoCompat::isNaN(v))
                    continue;
                ts->values[i] = (v - avg) / stddev_value;
            }
        }
        return group;
    };
    return aggrFuncExt(afe, tss, afa.ae->modifier, afa.ae->limit, true);
}

TimeseriesList aggrFuncCountValues(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 2);
    String dst_label = getString(args[0], 0);

    /// Remove dstLabel from grouping like Prometheus does. VictoriaMetrics changes the modifier of the expression
    /// itself; the result of one evaluation is the same with a copy.
    ModifierExpr modifier = afa.ae->modifier;
    String op = GoCompat::toLower(modifier.op);
    if (op == "without")
        modifier.args.push_back(dst_label);
    else if (op == "by")
        std::erase(modifier.args, dst_label);

    const Int64 max_series_per_aggr_func = afa.ec->settings->max_series_per_aggr_func;
    auto too_many_series = [&]
    {
        return Exception(
            ErrorCodes::TOO_MANY_ROWS,
            "more than -search.maxSeriesPerAggrFunc={} are generated by count_values()",
            max_series_per_aggr_func);
    };

    auto afe = [&](const TimeseriesList & tss)
    {
        /// VictoriaMetrics keys a Go map by the value (so `-0` and `0` are one key) and returns its series in random
        /// order; here they come in the order the values are first seen.
        std::vector<TimeseriesPtr> rvs;
        std::unordered_map<Float64, size_t> index;
        for (const auto & ts : tss)
        {
            for (size_t i = 0; i < ts->values.size(); ++i)
            {
                Float64 v = ts->values[i];
                if (GoCompat::isNaN(v))
                    continue;
                Float64 key = v == 0 ? 0.0 : v;
                auto it = index.find(key);
                if (it == index.end())
                {
                    if (static_cast<Int64>(index.size()) >= max_series_per_aggr_func)
                        throw too_many_series();
                    auto dst = copyTimeseriesShallowTimestamps(*tss[0]);
                    dst->metric_name.removeTag(dst_label);
                    dst->metric_name.addTag(dst_label, GoCompat::formatFloat(v, 'f', -1));
                    std::fill(dst->values.begin(), dst->values.end(), nan);
                    it = index.emplace(key, rvs.size()).first;
                    rvs.push_back(std::move(dst));
                }
                auto & values = rvs[it->second]->values;
                if (GoCompat::isNaN(values[i]))
                    values[i] = 1;
                else
                    values[i]++;
            }
        }
        return rvs;
    };

    auto m = aggrPrepareSeries(args[1], modifier, afa.ae->limit, false);
    TimeseriesList rvs;
    rvs.reserve(m.size());
    for (auto & [_, tss] : m)
    {
        append(rvs, afe(tss));
        if (static_cast<Int64>(rvs.size()) > max_series_per_aggr_func)
            throw too_many_series();
    }
    return rvs;
}

bool lessWithNaNs(Float64 a, Float64 b)
{
    /// Consider NaNs are smaller than non-NaNs.
    if (GoCompat::isNaN(a))
        return !GoCompat::isNaN(b);
    if (GoCompat::isNaN(b))
        return false;
    return a < b;
}

bool greaterWithNaNs(Float64 a, Float64 b)
{
    /// Consider NaNs are bigger than non-NaNs.
    if (GoCompat::isNaN(a))
        return !GoCompat::isNaN(b);
    if (GoCompat::isNaN(b))
        return false;
    return a > b;
}

size_t getIntK(Float64 k, size_t max_v)
{
    if (GoCompat::isNaN(k))
        return 0;
    Int64 kn = floatToIntBounded(k);
    if (kn < 0)
        return 0;
    return std::min(static_cast<size_t>(kn), max_v);
}

void fillNaNsAtIdx(size_t idx, Float64 k, const TimeseriesList & tss)
{
    size_t kn = getIntK(k, tss.size());
    for (size_t i = 0; i < tss.size() - kn; ++i)
        tss[i]->values[idx] = nan;
}

void reverseSeries(TimeseriesList & tss)
{
    std::reverse(tss.begin(), tss.end());
}

TimeseriesPtr getRemainingSumTimeseries(
    const TimeseriesList & tss, const ModifierExpr & modifier, const std::vector<Float64> & ks, String remaining_sum_tag_name)
{
    if (remaining_sum_tag_name.empty() || tss.empty())
        return nullptr;
    auto dst = copyTimeseriesShallowTimestamps(*tss[0]);
    removeGroupTags(dst->metric_name, modifier);
    String tag_value = remaining_sum_tag_name;
    if (size_t n = remaining_sum_tag_name.find('='); n != String::npos)
    {
        tag_value = remaining_sum_tag_name.substr(n + 1);
        remaining_sum_tag_name.resize(n);
    }
    dst->metric_name.removeTag(remaining_sum_tag_name);
    dst->metric_name.addTag(remaining_sum_tag_name, tag_value);
    for (size_t i = 0; i < ks.size(); ++i)
    {
        size_t kn = getIntK(ks[i], tss.size());
        Float64 sum = 0;
        int count = 0;
        for (size_t j = 0; j < tss.size() - kn; ++j)
        {
            Float64 v = tss[j]->values[i];
            if (GoCompat::isNaN(v))
                continue;
            sum += v;
            ++count;
        }
        if (count == 0)
            sum = nan;
        dst->values[i] = sum;
    }
    return dst;
}

using RangeFunc = std::function<Float64(std::span<const Float64> values)>;

TimeseriesList getRangeTopKTimeseries(
    TimeseriesList & tss,
    const ModifierExpr & modifier,
    const std::vector<Float64> & ks,
    const String & remaining_sum_tag_name,
    const RangeFunc & f,
    bool is_reverse)
{
    struct TsWithValue
    {
        TimeseriesPtr ts;
        Float64 value;
    };
    std::vector<TsWithValue> maxs(tss.size());
    for (size_t i = 0; i < tss.size(); ++i)
        maxs[i] = TsWithValue{tss[i], f(tss[i]->values)};
    auto less_func = is_reverse ? greaterWithNaNs : lessWithNaNs;
    GoCompat::sortSlice(maxs.begin(), maxs.end(), [&](const TsWithValue & a, const TsWithValue & b) { return less_func(a.value, b.value); });
    for (size_t i = 0; i < maxs.size(); ++i)
        tss[i] = maxs[i].ts;

    TimeseriesPtr remaining_sum_ts = getRemainingSumTimeseries(tss, modifier, ks, remaining_sum_tag_name);
    for (size_t i = 0; i < ks.size(); ++i)
        fillNaNsAtIdx(i, ks[i], tss);
    if (remaining_sum_ts)
        tss.push_back(remaining_sum_ts);
    TimeseriesList res = removeEmptySeries(tss);
    reverseSeries(res);
    return res;
}

AggrFunc newAggrFuncTopK(bool is_reverse)
{
    return [is_reverse](AggrFuncArg & afa)
    {
        const auto & args = afa.args;
        expectTransformArgsNum(args, 2);
        std::vector<Float64> ks = getScalar(args[0], 0);
        auto afe = [&](TimeseriesList & tss, const ModifierExpr &)
        {
            auto less_func = is_reverse ? greaterWithNaNs : lessWithNaNs;
            for (size_t n = 0; n < tss[0]->values.size(); ++n)
            {
                GoCompat::sortSlice(
                    tss.begin(), tss.end(), [&](const TimeseriesPtr & a, const TimeseriesPtr & b) { return less_func(a->values[n], b->values[n]); });
                fillNaNsAtIdx(n, ks[n], tss);
            }
            TimeseriesList res = removeEmptySeries(tss);
            reverseSeries(res);
            return res;
        };
        return aggrFuncExt(afe, args[1], afa.ae->modifier, afa.ae->limit, true);
    };
}

Float64 avgValue(std::span<const Float64> values)
{
    Float64 sum = 0;
    int count = 0;
    for (Float64 v : values)
    {
        if (GoCompat::isNaN(v))
            continue;
        ++count;
        sum += v;
    }
    if (count == 0)
        return nan;
    return sum / static_cast<Float64>(count);
}

Float64 medianValue(std::span<const Float64> values)
{
    return quantile(0.5, values);
}

AggrFunc newAggrFuncRangeTopK(Float64 (*f)(std::span<const Float64>), bool is_reverse)
{
    return [f, is_reverse](AggrFuncArg & afa)
    {
        const auto & args = afa.args;
        if (args.size() < 2)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want at least {}", args.size(), 2);
        if (args.size() > 3)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want no more than {}", args.size(), 3);
        std::vector<Float64> ks = getScalar(args[0], 0);
        String remaining_sum_tag_name;
        if (args.size() == 3)
            remaining_sum_tag_name = getString(args[2], 2);
        auto afe = [&](TimeseriesList & tss, const ModifierExpr & modifier)
        { return getRangeTopKTimeseries(tss, modifier, ks, remaining_sum_tag_name, f, is_reverse); };
        return aggrFuncExt(afe, args[1], afa.ae->modifier, afa.ae->limit, true);
    };
}

/// `prepareForQuantileFloat64`: the values without NaNs, sorted (Go's `sort.Sort` with `x[i] < x[j]`).
std::vector<Float64> prepareForQuantile(std::span<const Float64> src)
{
    std::vector<Float64> dst;
    dst.reserve(src.size());
    for (Float64 v : src)
    {
        if (!GoCompat::isNaN(v))
            dst.push_back(v);
    }
    GoCompat::sortSlice(dst.begin(), dst.end(), [](Float64 a, Float64 b) { return a < b; });
    return dst;
}

std::vector<Float64> getPerPointMedians(const TimeseriesList & tss)
{
    if (tss.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: expecting non-empty tss");
    std::vector<Float64> medians(tss[0]->values.size());
    std::vector<Float64> values;
    for (size_t n = 0; n < medians.size(); ++n)
    {
        values.clear();
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[n];
            if (!GoCompat::isNaN(v))
                values.push_back(v);
        }
        medians[n] = quantile(0.5, values);
    }
    return medians;
}

std::vector<Float64> getPerPointMADs(const TimeseriesList & tss, const std::vector<Float64> & medians)
{
    std::vector<Float64> mads(medians.size());
    std::vector<Float64> values;
    for (size_t n = 0; n < medians.size(); ++n)
    {
        values.clear();
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[n];
            if (!GoCompat::isNaN(v))
                values.push_back(GoCompat::abs(v - medians[n]));
        }
        mads[n] = quantile(0.5, values);
    }
    return mads;
}

TimeseriesList aggrFuncMAD(TimeseriesList & tss)
{
    /// Calculate medians for each point across tss.
    std::vector<Float64> medians = getPerPointMedians(tss);
    /// Calculate MAD values multiplied by tolerance for each point across tss.
    /// See https://en.wikipedia.org/wiki/Median_absolute_deviation
    tss[0]->values = getPerPointMADs(tss, medians);
    return first(tss);
}

std::pair<std::vector<Float64>, std::vector<Float64>> getPerPointIQRBounds(const TimeseriesList & tss)
{
    if (tss.empty())
        return {};
    size_t points_len = tss[0]->values.size();
    std::vector<Float64> values;
    values.reserve(tss.size());
    std::vector<Float64> lower(points_len);
    std::vector<Float64> upper(points_len);
    for (size_t i = 0; i < points_len; ++i)
    {
        values.clear();
        for (const auto & ts : tss)
        {
            Float64 v = ts->values[i];
            if (!GoCompat::isNaN(v))
                values.push_back(v);
        }
        std::vector<Float64> qs = quantiles(iqr_phis, values);
        Float64 iqr = 1.5 * (qs[1] - qs[0]);
        lower[i] = qs[0] - iqr;
        upper[i] = qs[1] + iqr;
    }
    return {std::move(lower), std::move(upper)};
}

TimeseriesList aggrFuncOutliersIQR(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 1);
    auto afe = [](TimeseriesList & tss, const ModifierExpr &)
    {
        /// Calculate lower and upper bounds for interquartile range per each point across tss
        /// according to Outliers section at https://en.wikipedia.org/wiki/Interquartile_range
        auto [lower, upper] = getPerPointIQRBounds(tss);
        /// Leave only time series with outliers above upper bound or below lower bound.
        TimeseriesList tss_dst;
        for (const auto & ts : tss)
        {
            const auto & values = ts->values;
            for (size_t i = 0; i < values.size(); ++i)
            {
                Float64 v = values[i];
                if (v > upper[i] || v < lower[i])
                {
                    tss_dst.push_back(ts);
                    break;
                }
            }
        }
        return tss_dst;
    };
    return aggrFuncExt(afe, args[0], afa.ae->modifier, afa.ae->limit, true);
}

TimeseriesList aggrFuncOutliersMAD(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 2);
    std::vector<Float64> tolerances = getScalar(args[0], 0);
    auto afe = [&](TimeseriesList & tss, const ModifierExpr &)
    {
        /// Calculate medians for each point across tss.
        std::vector<Float64> medians = getPerPointMedians(tss);
        /// Calculate MAD values multiplied by tolerance for each point across tss.
        /// See https://en.wikipedia.org/wiki/Median_absolute_deviation
        std::vector<Float64> mads = getPerPointMADs(tss, medians);
        for (size_t n = 0; n < mads.size(); ++n)
            mads[n] *= tolerances[n];
        /// Leave only time series with at least a single peak above the MAD multiplied by tolerance.
        TimeseriesList tss_dst;
        for (const auto & ts : tss)
        {
            const auto & values = ts->values;
            for (size_t n = 0; n < values.size(); ++n)
            {
                Float64 ad = GoCompat::abs(values[n] - medians[n]);
                if (ad > mads[n])
                {
                    tss_dst.push_back(ts);
                    break;
                }
            }
        }
        return tss_dst;
    };
    return aggrFuncExt(afe, args[1], afa.ae->modifier, afa.ae->limit, true);
}

TimeseriesList aggrFuncOutliersK(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 2);
    std::vector<Float64> ks = getScalar(args[0], 0);
    auto afe = [&](TimeseriesList & tss, const ModifierExpr &)
    {
        /// Calculate medians for each point across tss.
        std::vector<Float64> medians = getPerPointMedians(tss);
        /// Return topK time series with the highest variance from median.
        auto f = [&](std::span<const Float64> values)
        {
            Float64 sum2 = 0;
            for (size_t n = 0; n < values.size(); ++n)
            {
                Float64 d = values[n] - medians[n];
                sum2 += d * d;
            }
            return sum2;
        };
        return getRangeTopKTimeseries(tss, afa.ae->modifier, ks, "", f, false);
    };
    return aggrFuncExt(afe, args[1], afa.ae->modifier, afa.ae->limit, true);
}

UInt64 getHash(const MetricName & mn)
{
    /// `xxhash.Digest` over the metric group and the tags, which is the hash of their concatenation.
    String buf = mn.metric_group;
    for (const auto & tag : mn.tags)
    {
        buf += tag.key;
        buf += tag.value;
    }
    return XXH_INLINE_XXH64(buf.data(), buf.size(), 0);
}

TimeseriesList aggrFuncLimitK(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 2);
    Int64 limit = getIntNumber(args[0], 0);
    if (limit < 0)
        limit = 0;
    auto afe = [limit](TimeseriesList & tss, const ModifierExpr &)
    {
        /// Sort series by metricName hash in order to get consistent set of output series
        /// across multiple calls to limitk() function.
        /// Sort series by hash in order to guarantee uniform selection across series.
        struct HashSeries
        {
            UInt64 h;
            TimeseriesPtr ts;
        };
        std::vector<HashSeries> hss(tss.size());
        for (size_t i = 0; i < tss.size(); ++i)
            hss[i] = HashSeries{getHash(tss[i]->metric_name), tss[i]};
        GoCompat::sortSlice(hss.begin(), hss.end(), [](const HashSeries & a, const HashSeries & b) { return a.h < b.h; });
        for (size_t i = 0; i < hss.size(); ++i)
            tss[i] = hss[i].ts;
        if (static_cast<size_t>(limit) < tss.size())
            tss.resize(static_cast<size_t>(limit));
        return tss;
    };
    return aggrFuncExt(afe, args[1], afa.ae->modifier, afa.ae->limit, true);
}

TimeseriesList aggrFuncQuantiles(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    if (args.size() < 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args: {}; expecting at least 3 args", args.size());
    String dst_label = getString(args[0], 0);
    size_t phis_count = args.size() - 2;
    std::vector<Float64> phis(phis_count);
    for (size_t i = 0; i < phis_count; ++i)
    {
        std::vector<Float64> phis_local = getScalar(args[i + 1], static_cast<int>(i + 1));
        if (phis_local.empty())
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: expecting at least a single sample");
        phis[i] = phis_local[0];
    }
    const auto & arg_orig = args.back();
    auto afe = [&](TimeseriesList & tss, const ModifierExpr &)
    {
        TimeseriesList tss_dst(phis_count);
        for (size_t j = 0; j < phis_count; ++j)
        {
            auto ts = copyTimeseriesShallowTimestamps(*tss[0]);
            ts->metric_name.removeTag(dst_label);
            /// `fmt.Sprintf("%g", phi)`, which is `strconv.FormatFloat(phi, 'g', -1, 64)`.
            ts->metric_name.addTag(dst_label, GoCompat::formatFloat(phis[j], 'g', -1));
            tss_dst[j] = std::move(ts);
        }

        std::vector<Float64> values;
        for (size_t n = 0; n < tss[0]->values.size(); ++n)
        {
            values.clear();
            for (const auto & ts : tss)
                values.push_back(ts->values[n]);
            std::vector<Float64> qs = quantiles(phis, values);
            for (size_t j = 0; j < tss_dst.size(); ++j)
                tss_dst[j]->values[n] = qs[j];
        }
        return tss_dst;
    };
    return aggrFuncExt(afe, arg_orig, afa.ae->modifier, afa.ae->limit, false);
}

AggrFuncExtFunc newAggrQuantileFunc(std::vector<Float64> phis_arg)
{
    return [phis = std::move(phis_arg)](TimeseriesList & tss, const ModifierExpr &)
    {
        auto & dst = *tss[0];
        std::vector<Float64> values;
        for (size_t n = 0; n < dst.values.size(); ++n)
        {
            values.clear();
            for (const auto & ts : tss)
                values.push_back(ts->values[n]);
            dst.values[n] = quantile(phis[n], values);
        }
        return first(tss);
    };
}

TimeseriesList aggrFuncQuantile(AggrFuncArg & afa)
{
    const auto & args = afa.args;
    expectTransformArgsNum(args, 2);
    std::vector<Float64> phis = getScalar(args[0], 0);
    return aggrFuncExt(newAggrQuantileFunc(std::move(phis)), args[1], afa.ae->modifier, afa.ae->limit, false);
}

TimeseriesList aggrFuncMedian(AggrFuncArg & afa)
{
    TimeseriesList tss = getAggrTimeseries(afa.args);
    std::vector<Float64> phis = evalNumber(*afa.ec, 0.5)[0]->values;
    return aggrFuncExt(newAggrQuantileFunc(std::move(phis)), tss, afa.ae->modifier, afa.ae->limit, false);
}

const std::unordered_map<std::string_view, AggrFunc> & aggrFuncs()
{
    static const std::unordered_map<std::string_view, AggrFunc> funcs = {
        {"any", aggrFuncAny},
        {"avg", newAggrFunc(aggrFuncAvg)},
        {"bottomk", newAggrFuncTopK(true)},
        {"bottomk_avg", newAggrFuncRangeTopK(avgValue, true)},
        {"bottomk_max", newAggrFuncRangeTopK([](std::span<const Float64> v) { return maxValue(v); }, true)},
        {"bottomk_median", newAggrFuncRangeTopK(medianValue, true)},
        {"bottomk_last", newAggrFuncRangeTopK([](std::span<const Float64> v) { return lastValue(v); }, true)},
        {"bottomk_min", newAggrFuncRangeTopK([](std::span<const Float64> v) { return minValue(v); }, true)},
        {"count", newAggrFunc(aggrFuncCount)},
        {"count_values", aggrFuncCountValues},
        {"distinct", newAggrFunc(aggrFuncDistinct)},
        {"geomean",
         [](AggrFuncArg & afa)
         {
             TimeseriesList tss = getAggrTimeseries(afa.args);
             bool use_fma = useFma(afa);
             return aggrFuncExt(
                 [use_fma](TimeseriesList & group, const ModifierExpr &) { return aggrFuncGeomean(group, use_fma); },
                 tss,
                 afa.ae->modifier,
                 afa.ae->limit,
                 false);
         }},
        {"group", newAggrFunc(aggrFuncGroup)},
        {"histogram",
         [](AggrFuncArg & afa)
         {
             TimeseriesList tss = getAggrTimeseries(afa.args);
             bool use_fma = useFma(afa);
             return aggrFuncExt(
                 [use_fma](TimeseriesList & group, const ModifierExpr &) { return aggrFuncHistogram(group, use_fma); },
                 tss,
                 afa.ae->modifier,
                 afa.ae->limit,
                 false);
         }},
        {"limitk", aggrFuncLimitK},
        {"mad", newAggrFunc(aggrFuncMAD)},
        {"max", newAggrFunc(aggrFuncMax)},
        {"median", aggrFuncMedian},
        {"min", newAggrFunc(aggrFuncMin)},
        {"mode", newAggrFunc(aggrFuncMode)},
        {"outliers_iqr", aggrFuncOutliersIQR},
        {"outliers_mad", aggrFuncOutliersMAD},
        {"outliersk", aggrFuncOutliersK},
        {"quantile", aggrFuncQuantile},
        {"quantiles", aggrFuncQuantiles},
        {"share", aggrFuncShare},
        {"stddev", newAggrFunc(aggrFuncStddev)},
        {"stdvar", newAggrFunc(aggrFuncStdvar)},
        {"sum", newAggrFunc(aggrFuncSum)},
        {"sum2", newAggrFunc(aggrFuncSum2)},
        {"topk", newAggrFuncTopK(false)},
        {"topk_avg", newAggrFuncRangeTopK(avgValue, false)},
        {"topk_max", newAggrFuncRangeTopK([](std::span<const Float64> v) { return maxValue(v); }, false)},
        {"topk_median", newAggrFuncRangeTopK(medianValue, false)},
        {"topk_last", newAggrFuncRangeTopK([](std::span<const Float64> v) { return lastValue(v); }, false)},
        {"topk_min", newAggrFuncRangeTopK([](std::span<const Float64> v) { return minValue(v); }, false)},
        {"zscore", aggrFuncZScore},
    };
    return funcs;
}

}

const AggrFunc * getAggrFunc(std::string_view name)
{
    const auto & funcs = aggrFuncs();
    auto it = funcs.find(GoCompat::toLower(name));
    return it == funcs.end() ? nullptr : &it->second;
}

void removeGroupTags(MetricName & metric_name, const ModifierExpr & modifier)
{
    String group_op = GoCompat::toLower(modifier.op);
    if (group_op.empty() || group_op == "by")
    {
        metric_name.removeTagsOn(modifier.args);
    }
    else if (group_op == "without")
    {
        metric_name.removeTagsIgnoring(modifier.args);
        /// Reset metric group as Prometheus does on `aggr(...) without (...)` call.
        metric_name.resetMetricGroup();
    }
    else
    {
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unknown group modifier: {}", group_op);
    }
}

Int64 floatToIntBounded(Float64 f)
{
    if (f > static_cast<Float64>(std::numeric_limits<Int64>::max()))
        return std::numeric_limits<Int64>::max();
    if (f < static_cast<Float64>(std::numeric_limits<Int64>::min()))
        return std::numeric_limits<Int64>::min();
    /// `int(f)`: NaN and 2^63 give `math.MinInt64` on amd64.
    return GoCompat::float64ToInt64(f);
}

Float64 lastValue(std::span<const Float64> values)
{
    values = skipTrailingNaNs(values);
    if (values.empty())
        return nan;
    return values.back();
}

Float64 maxValue(std::span<const Float64> values)
{
    Float64 max_v = nan;
    while (!values.empty() && GoCompat::isNaN(max_v))
    {
        max_v = values[0];
        values = values.subspan(1);
    }
    for (Float64 v : values)
    {
        if (!GoCompat::isNaN(v) && v > max_v)
            max_v = v;
    }
    return max_v;
}

Float64 minValue(std::span<const Float64> values)
{
    Float64 min_v = nan;
    while (!values.empty() && GoCompat::isNaN(min_v))
    {
        min_v = values[0];
        values = values.subspan(1);
    }
    for (Float64 v : values)
    {
        if (!GoCompat::isNaN(v) && v < min_v)
            min_v = v;
    }
    return min_v;
}

Float64 modeNoNaNs(Float64 prev_value, std::span<Float64> a)
{
    if (a.empty())
        return prev_value;
    GoCompat::sortFloat64s(a.begin(), a.end());
    Int64 j = -1;
    Int64 d_max = 0;
    Float64 mode = prev_value;
    for (size_t i = 0; i < a.size(); ++i)
    {
        Float64 v = a[i];
        if (prev_value == v)
            continue;
        if (Int64 d = static_cast<Int64>(i) - j; d > d_max || GoCompat::isNaN(mode))
        {
            d_max = d;
            mode = prev_value;
        }
        j = static_cast<Int64>(i);
        prev_value = v;
    }
    if (Int64 d = static_cast<Int64>(a.size()) - j; d > d_max || GoCompat::isNaN(mode))
        mode = prev_value;
    return mode;
}

Float64 quantileSorted(Float64 phi, std::span<const Float64> values)
{
    if (values.empty() || GoCompat::isNaN(phi))
        return nan;
    if (phi < 0)
        return GoCompat::inf(-1);
    if (phi > 1)
        return GoCompat::inf(1);
    Float64 n = static_cast<Float64>(values.size());
    Float64 rank = phi * (n - 1);

    Float64 lower_index = GoCompat::max(0, GoCompat::floor(rank));
    Float64 upper_index = GoCompat::min(n - 1, lower_index + 1);

    Float64 weight = rank - GoCompat::floor(rank);
    return values[GoCompat::float64ToInt64(lower_index)] * (1 - weight) + values[GoCompat::float64ToInt64(upper_index)] * weight;
}

Float64 quantile(Float64 phi, std::span<const Float64> origin_values)
{
    std::vector<Float64> a = prepareForQuantile(origin_values);
    return quantileSorted(phi, a);
}

std::vector<Float64> quantiles(std::span<const Float64> phis, std::span<const Float64> origin_values)
{
    std::vector<Float64> a = prepareForQuantile(origin_values);
    std::vector<Float64> qs;
    qs.reserve(phis.size());
    for (Float64 phi : phis)
        qs.push_back(quantileSorted(phi, a));
    return qs;
}

}

}

#pragma clang diagnostic pop
