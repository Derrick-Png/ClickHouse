/// Ported from VictoriaMetrics `app/vmselect/promql/rollup.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster (no 1.148.x fix changes this file),
/// and the `Histogram` of `github.com/VictoriaMetrics/metrics` (`histogram.go`, MIT), vendored there.

#include <Storages/TimeSeries/MetricsQL/Rollup.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#include <array>
#include <bit>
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

bool isNaN(Float64 f)
{
    return f != f;
}

/// `decimal.IsStaleNaN`: the Prometheus staleness marker.
bool isStaleNaN(Float64 f)
{
    return std::bit_cast<UInt64>(f) == 0x7ff0000000000002ULL;
}

String formatFloat(Float64 f, char fmt, int prec)
{
    String res;
    GoCompat::appendFloat(res, f, fmt, prec);
    return res;
}

String exprString(const Expr & e)
{
    return e.toString();
}

/// Adds the text of `e` as a prefix of the message, like Go's `fmt.Errorf("...: %w", err)`.
[[noreturn]] void rethrowWithPrefix(Exception & e, const String & prefix)
{
    throw Exception(e.code(), "{}: {}", prefix, e.message());
}

void expectRollupArgsNum(const std::vector<RollupArg> & args, size_t expected_num)
{
    if (args.size() == expected_num)
        return;
    throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want {}", args.size(), expected_num);
}

Float64 rollupFake(RollupFuncArg &)
{
    throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: rollupFake shouldn't be called");
}


/// ---- The `Histogram` of `github.com/VictoriaMetrics/metrics`, as `histogram_over_time` uses it ----

constexpr int e10_min = -9;
constexpr int e10_max = 18;
constexpr int buckets_per_decimal = 18;
constexpr int decimal_buckets_count = e10_max - e10_min;
constexpr int buckets_count = decimal_buckets_count * buckets_per_decimal;

/// `bucketRanges`: computed once per process in Go. `bucketMultiplier = math.Pow(10, 1.0/bucketsPerDecimal)` reaches
/// `math.Exp`, so the table depends on the CPU path of `exp`.
const std::vector<String> & getBucketRanges(bool use_fma)
{
    static const auto make = [](bool fma)
    {
        std::vector<String> ranges(buckets_count);
        Float64 bucket_multiplier = GoCompat::pow(10, 1.0 / buckets_per_decimal, fma);
        Float64 v = GoCompat::pow10(e10_min);
        String start = formatFloat(v, 'e', 3);
        for (int i = 0; i < buckets_count; ++i)
        {
            v *= bucket_multiplier;
            String end = formatFloat(v, 'e', 3);
            ranges[i] = start + "..." + end;
            start = std::move(end);
        }
        return ranges;
    };
    static const std::vector<String> with_fma = make(true);
    static const std::vector<String> without_fma = make(false);
    return use_fma ? with_fma : without_fma;
}

const String & lowerBucketRange()
{
    static const String s = "0..." + formatFloat(GoCompat::pow10(e10_min), 'e', 3);
    return s;
}

const String & upperBucketRange()
{
    static const String s = formatFloat(GoCompat::pow10(e10_max), 'e', 3) + "...+Inf";
    return s;
}

struct Histogram
{
    std::array<std::unique_ptr<std::array<UInt64, buckets_per_decimal>>, decimal_buckets_count> decimal_buckets;
    UInt64 lower = 0;
    UInt64 upper = 0;
    Float64 sum = 0;

    void reset()
    {
        for (auto & db : decimal_buckets)
        {
            if (db)
                db->fill(0);
        }
        lower = 0;
        upper = 0;
        sum = 0;
    }

    void update(Float64 v)
    {
        if (isNaN(v) || v < 0)
            return;
        Float64 bucket_idx = (GoCompat::log10(v) - e10_min) * buckets_per_decimal;
        sum += v;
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
            /// `uint(bucketIdx)`: `bucket_idx` is in [0, buckets_count) here, so the conversion is exact truncation.
            UInt64 idx = static_cast<UInt64>(bucket_idx);
            if (bucket_idx == static_cast<Float64>(idx) && idx > 0)
            {
                /// Edge case for 10^n values, which must go to the lower bucket
                /// according to Prometheus logic for `le`-based histograms.
                --idx;
            }
            UInt64 decimal_bucket_idx = idx / buckets_per_decimal;
            UInt64 offset = idx % buckets_per_decimal;
            auto & db = decimal_buckets[decimal_bucket_idx];
            if (!db)
                db = std::make_unique<std::array<UInt64, buckets_per_decimal>>();
            ++(*db)[offset];
        }
    }

    template <typename F>
    void visitNonZeroBuckets(bool use_fma, F && f) const
    {
        if (lower > 0)
            f(lowerBucketRange(), lower);
        const auto & ranges = getBucketRanges(use_fma);
        for (size_t decimal_bucket_idx = 0; decimal_bucket_idx < decimal_buckets.size(); ++decimal_bucket_idx)
        {
            const auto & db = decimal_buckets[decimal_bucket_idx];
            if (!db)
                continue;
            for (size_t offset = 0; offset < db->size(); ++offset)
            {
                UInt64 count = (*db)[offset];
                if (count > 0)
                    f(ranges[decimal_bucket_idx * buckets_per_decimal + offset], count);
            }
        }
        if (upper > 0)
            f(upperBucketRange(), upper);
    }
};


/// ---- Factories ----

NewRollupFunc newRollupFuncOneArg(RollupFunc rf)
{
    return [rf](const std::vector<RollupArg> & args, const EvalConfig &)
    {
        expectRollupArgsNum(args, 1);
        return rf;
    };
}

NewRollupFunc newRollupFuncTwoArgs(RollupFunc rf)
{
    return [rf](const std::vector<RollupArg> & args, const EvalConfig &)
    {
        expectRollupArgsNum(args, 2);
        return rf;
    };
}

NewRollupFunc newRollupFuncOneOrTwoArgs(RollupFunc rf)
{
    return [rf](const std::vector<RollupArg> & args, const EvalConfig &)
    {
        if (args.empty() || args.size() > 2)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want 1...2", args.size());
        return rf;
    };
}

RollupFunc newRollupHoltWinters(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 3);
    auto sfs = getScalar(args[1], 1);
    auto tfs = getScalar(args[2], 2);
    return [sfs, tfs](RollupFuncArg & rfa) -> Float64
    {
        /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
        auto values = rfa.values;
        if (values.empty())
            return nan;
        Float64 sf = sfs[rfa.idx];
        if (sf < 0 || sf > 1)
            return nan;
        Float64 tf = tfs[rfa.idx];
        if (tf < 0 || tf > 1)
            return nan;

        /// See https://en.wikipedia.org/wiki/Exponential_smoothing#Double_exponential_smoothing_%28Holt_linear%29 .
        Float64 s0 = rfa.prev_value;
        if (isNaN(s0))
        {
            s0 = values[0];
            values = values.subspan(1);
            if (values.empty())
                return s0;
        }
        Float64 b0 = values[0] - s0;
        for (Float64 v : values)
        {
            Float64 s1 = sf * v + (1 - sf) * (s0 + b0);
            Float64 b1 = tf * (s1 - s0) + (1 - tf) * b0;
            s0 = s1;
            b0 = b1;
        }
        return s0;
    };
}

RollupFunc newRollupPredictLinear(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    auto secs = getScalar(args[1], 1);
    return [secs](RollupFuncArg & rfa) -> Float64
    {
        auto [v, k] = linearRegression(rfa.values, rfa.timestamps, rfa.curr_timestamp);
        if (isNaN(v))
            return nan;
        Float64 sec = secs[rfa.idx];
        return v + k * sec;
    };
}

bool areConstValues(std::span<const Float64> values)
{
    if (values.size() <= 1)
        return true;
    Float64 v_prev = values[0];
    for (Float64 v : values.subspan(1))
    {
        if (v != v_prev)
            return false;
        v_prev = v;
    }
    return true;
}

RollupFunc newRollupDurationOverTime(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    auto d_maxs = getScalar(args[1], 1);
    return [d_maxs](RollupFuncArg & rfa) -> Float64
    {
        /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
        auto timestamps = rfa.timestamps;
        if (timestamps.empty())
            return nan;
        Int64 t_prev = timestamps[0];
        Int64 d_sum = 0;
        Int64 d_max = GoCompat::float64ToInt64(d_maxs[rfa.idx] * 1000);
        for (Int64 t : timestamps)
        {
            Int64 d = t - t_prev;
            if (d <= d_max)
                d_sum += d;
            t_prev = t;
        }
        return static_cast<Float64>(d_sum) / 1000;
    };
}

using FilterFunc = Float64 (*)(std::span<const Float64> values, Float64 limit);

Float64 countFilterLE(std::span<const Float64> values, Float64 le)
{
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v <= le)
            ++n;
    }
    return static_cast<Float64>(n);
}

Float64 countFilterGT(std::span<const Float64> values, Float64 gt)
{
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v > gt)
            ++n;
    }
    return static_cast<Float64>(n);
}

Float64 countFilterEQ(std::span<const Float64> values, Float64 eq)
{
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v == eq)
            ++n;
    }
    return static_cast<Float64>(n);
}

Float64 countFilterNE(std::span<const Float64> values, Float64 ne)
{
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v != ne)
            ++n;
    }
    return static_cast<Float64>(n);
}

Float64 sumFilterEQ(std::span<const Float64> values, Float64 eq)
{
    Float64 sum = 0;
    for (Float64 v : values)
    {
        if (v == eq)
            sum += v;
    }
    return sum;
}

Float64 sumFilterLE(std::span<const Float64> values, Float64 le)
{
    Float64 sum = 0;
    for (Float64 v : values)
    {
        if (v <= le)
            sum += v;
    }
    return sum;
}

Float64 sumFilterGT(std::span<const Float64> values, Float64 gt)
{
    Float64 sum = 0;
    for (Float64 v : values)
    {
        if (v > gt)
            sum += v;
    }
    return sum;
}

RollupFunc newRollupFilter(const std::vector<RollupArg> & args, FilterFunc f)
{
    expectRollupArgsNum(args, 2);
    auto limits = getScalar(args[1], 1);
    return [limits, f](RollupFuncArg & rfa) -> Float64
    {
        /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
        auto values = rfa.values;
        if (values.empty())
            return nan;
        Float64 limit = limits[rfa.idx];
        return f(values, limit);
    };
}

RollupFunc newRollupAvgFilter(const std::vector<RollupArg> & args, FilterFunc f)
{
    auto rf = newRollupFilter(args, f);
    return [rf](RollupFuncArg & rfa) -> Float64
    {
        Float64 n = rf(rfa);
        return n / static_cast<Float64>(rfa.values.size());
    };
}

NewRollupFunc newRollupFilterFactory(FilterFunc f)
{
    return [f](const std::vector<RollupArg> & args, const EvalConfig &) { return newRollupFilter(args, f); };
}

NewRollupFunc newRollupAvgFilterFactory(FilterFunc f)
{
    return [f](const std::vector<RollupArg> & args, const EvalConfig &) { return newRollupAvgFilter(args, f); };
}

std::pair<Float64, Float64> rollupHoeffdingBoundInternal(RollupFuncArg & rfa, const std::vector<Float64> & phis)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return {nan, nan};
    if (values.size() == 1)
        return {0, values[0]};
    Float64 v_max = rollupMax(rfa);
    Float64 v_min = rollupMin(rfa);
    Float64 v_avg = rollupAvg(rfa);
    Float64 v_range = v_max - v_min;
    if (v_range <= 0)
        return {0, v_avg};
    Float64 phi = phis[rfa.idx];
    if (phi >= 1)
        return {inf, v_avg};
    if (phi <= 0)
        return {0, v_avg};
    /// See https://en.wikipedia.org/wiki/Hoeffding%27s_inequality
    Float64 bound = v_range * GoCompat::sqrt(GoCompat::log(1 / (1 - phi)) / (2 * static_cast<Float64>(values.size())));
    return {bound, v_avg};
}

RollupFunc newRollupHoeffdingBoundLower(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    auto phis = getScalar(args[0], 0);
    return [phis](RollupFuncArg & rfa) -> Float64
    {
        auto [bound, avg] = rollupHoeffdingBoundInternal(rfa, phis);
        return avg - bound;
    };
}

RollupFunc newRollupHoeffdingBoundUpper(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    auto phis = getScalar(args[0], 0);
    return [phis](RollupFuncArg & rfa) -> Float64
    {
        auto [bound, avg] = rollupHoeffdingBoundInternal(rfa, phis);
        return avg + bound;
    };
}

RollupFunc newRollupQuantiles(const std::vector<RollupArg> & args, const EvalConfig &)
{
    if (args.size() < 3)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args: {}; want at least 3 args", args.size());
    const auto * tss_phi = std::get_if<TimeseriesList>(&args[0]);
    if (!tss_phi)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected type for phi arg: *metricsql.RollupExpr; want string");
    String phi_label = getString(*tss_phi, 0);
    size_t phi_args_count = args.size() - 2;
    std::vector<Float64> phis(phi_args_count);
    std::vector<String> phi_strs(phi_args_count);
    for (size_t i = 0; i < phi_args_count; ++i)
    {
        std::vector<Float64> phi_values;
        try
        {
            phi_values = getScalar(args[i + 1], static_cast<int>(i + 1));
        }
        catch (Exception & e)
        {
            rethrowWithPrefix(e, "cannot obtain phi from arg #" + std::to_string(i + 1));
        }
        phis[i] = phi_values.at(0);
        phi_strs[i] = formatFloat(phi_values[0], 'g', -1);
    }
    return [phi_label, phis, phi_strs](RollupFuncArg & rfa) -> Float64
    {
        /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
        auto values = rfa.values;
        if (values.empty())
            return nan;
        auto qs = quantiles(phis, values);
        int idx = rfa.idx;
        TimeseriesMap & tsm = *rfa.tsm;
        for (size_t i = 0; i < phi_strs.size(); ++i)
        {
            auto & ts = tsm.getOrCreateTimeseries(phi_label, phi_strs[i]);
            ts.values[idx] = qs[i];
        }
        return nan;
    };
}

RollupFunc newRollupQuantile(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    auto phis = getScalar(args[0], 0);
    return [phis](RollupFuncArg & rfa) -> Float64
    {
        /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
        Float64 phi = phis[rfa.idx];
        return quantile(phi, rfa.values);
    };
}

RollupFunc newRollupCountValues(const std::vector<RollupArg> & args, const EvalConfig &)
{
    expectRollupArgsNum(args, 2);
    const auto * tss_label_num = std::get_if<TimeseriesList>(&args[0]);
    if (!tss_label_num)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "unexpected type for labelName arg; got *metricsql.RollupExpr; want []*promql.timeseries");
    String label_name;
    try
    {
        label_name = getString(*tss_label_num, 0);
    }
    catch (Exception & e)
    {
        rethrowWithPrefix(e, "cannot get labelName");
    }
    return [label_name](RollupFuncArg & rfa) -> Float64
    {
        TimeseriesMap & tsm = *rfa.tsm;
        int idx = rfa.idx;
        /// Note: the code below may create very big number of time series
        /// if the number of unique values in rfa.values is big.
        for (Float64 v : rfa.values)
        {
            String label_value = formatFloat(v, 'g', -1);
            auto & ts = tsm.getOrCreateTimeseries(label_name, label_value);
            Float64 count = ts.values[idx];
            if (isNaN(count))
                count = 1;
            else
                ++count;
            ts.values[idx] = count;
        }
        return nan;
    };
}

RollupFunc newRollupHistogram(const std::vector<RollupArg> & args, const EvalConfig & ec)
{
    expectRollupArgsNum(args, 1);
    bool use_fma = ec.settings->exp_with_fma;
    return [use_fma](RollupFuncArg & rfa) -> Float64
    {
        TimeseriesMap & tsm = *rfa.tsm;
        if (!tsm.histogram)
            tsm.histogram = std::make_shared<Histogram>();
        auto & h = *static_cast<Histogram *>(tsm.histogram.get());
        h.reset();
        for (Float64 v : rfa.values)
            h.update(v);
        int idx = rfa.idx;
        h.visitNonZeroBuckets(use_fma, [&](const String & vmrange, UInt64 count)
        {
            auto & ts = tsm.getOrCreateTimeseries("vmrange", vmrange);
            ts.values[idx] = static_cast<Float64>(count);
        });
        return nan;
    };
}

NewRollupFunc newRollupGeomean()
{
    return [](const std::vector<RollupArg> & args, const EvalConfig & ec)
    {
        expectRollupArgsNum(args, 1);
        bool use_fma = ec.settings->exp_with_fma;
        return RollupFunc([use_fma](RollupFuncArg & rfa) { return rollupGeomean(rfa, use_fma); });
    };
}

/// `getCandlestickValues` returns a subset of rfa.values suitable for `rollup_candlestick`.
std::span<const Float64> getCandlestickValues(const RollupFuncArg & rfa)
{
    Int64 curr_timestamp = rfa.curr_timestamp;
    auto timestamps = rfa.timestamps;
    while (!timestamps.empty() && timestamps.back() >= curr_timestamp)
        timestamps = timestamps.first(timestamps.size() - 1);
    if (timestamps.empty())
        return {};
    return rfa.values.first(timestamps.size());
}

Float64 getFirstValueForCandlestick(const RollupFuncArg & rfa)
{
    if (rfa.prev_timestamp + rfa.window >= rfa.curr_timestamp)
        return rfa.prev_value;
    return nan;
}


/// ---- The function tables ----

const std::unordered_map<String, NewRollupFunc> & rollupFuncs()
{
    static const std::unordered_map<String, NewRollupFunc> funcs = {
        {"absent_over_time", newRollupFuncOneArg(rollupAbsent)},
        {"aggr_over_time", newRollupFuncTwoArgs(rollupFake)},
        {"ascent_over_time", newRollupFuncOneArg(rollupAscentOverTime)},
        {"avg_over_time", newRollupFuncOneArg(rollupAvg)},
        {"changes", newRollupFuncOneArg(rollupChanges)},
        {"changes_prometheus", newRollupFuncOneArg(rollupChangesPrometheus)},
        {"count_eq_over_time", newRollupFilterFactory(countFilterEQ)},
        {"count_gt_over_time", newRollupFilterFactory(countFilterGT)},
        {"count_le_over_time", newRollupFilterFactory(countFilterLE)},
        {"count_ne_over_time", newRollupFilterFactory(countFilterNE)},
        {"count_over_time", newRollupFuncOneArg(rollupCount)},
        {"count_values_over_time", newRollupCountValues},
        {"decreases_over_time", newRollupFuncOneArg(rollupDecreases)},
        {"default_rollup", newRollupFuncOneArg(rollupDefault)},
        {"delta", newRollupFuncOneArg(rollupDelta)},
        {"delta_prometheus", newRollupFuncOneArg(rollupDeltaPrometheus)},
        {"deriv", newRollupFuncOneArg(rollupDerivSlow)},
        {"deriv_fast", newRollupFuncOneArg(rollupDerivFast)},
        {"descent_over_time", newRollupFuncOneArg(rollupDescentOverTime)},
        {"distinct_over_time", newRollupFuncOneArg(rollupDistinct)},
        {"duration_over_time", newRollupDurationOverTime},
        {"first_over_time", newRollupFuncOneArg(rollupFirst)},
        {"geomean_over_time", newRollupGeomean()},
        {"histogram_over_time", newRollupHistogram},
        {"hoeffding_bound_lower", newRollupHoeffdingBoundLower},
        {"hoeffding_bound_upper", newRollupHoeffdingBoundUpper},
        {"holt_winters", newRollupHoltWinters},
        {"idelta", newRollupFuncOneArg(rollupIdelta)},
        {"ideriv", newRollupFuncOneArg(rollupIderiv)},
        {"increase", newRollupFuncOneArg(rollupDelta)},
        {"increase_prometheus", newRollupFuncOneArg(rollupDeltaPrometheus)},
        {"increase_pure", newRollupFuncOneArg(rollupIncreasePure)},
        {"increases_over_time", newRollupFuncOneArg(rollupIncreases)},
        {"integrate", newRollupFuncOneArg(rollupIntegrate)},
        {"irate", newRollupFuncOneArg(rollupIderiv)},
        {"lag", newRollupFuncOneArg(rollupLag)},
        {"last_over_time", newRollupFuncOneArg(rollupLast)},
        {"lifetime", newRollupFuncOneArg(rollupLifetime)},
        {"mad_over_time", newRollupFuncOneArg(rollupMAD)},
        {"max_over_time", newRollupFuncOneArg(rollupMax)},
        {"median_over_time", newRollupFuncOneArg(rollupMedian)},
        {"min_over_time", newRollupFuncOneArg(rollupMin)},
        {"mode_over_time", newRollupFuncOneArg(rollupModeOverTime)},
        {"outlier_iqr_over_time", newRollupFuncOneArg(rollupOutlierIQR)},
        {"predict_linear", newRollupPredictLinear},
        {"present_over_time", newRollupFuncOneArg(rollupPresent)},
        {"quantile_over_time", newRollupQuantile},
        {"quantiles_over_time", newRollupQuantiles},
        {"range_over_time", newRollupFuncOneArg(rollupRange)},
        {"rate", newRollupFuncOneArg(rollupDerivFast)},
        {"rate_prometheus", newRollupFuncOneArg(rollupDerivFastPrometheus)},
        {"rate_over_sum", newRollupFuncOneArg(rollupRateOverSum)},
        {"resets", newRollupFuncOneArg(rollupResets)},
        {"rollup", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_candlestick", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_delta", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_deriv", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_increase", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_rate", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"rollup_scrape_interval", newRollupFuncOneOrTwoArgs(rollupFake)},
        {"scrape_interval", newRollupFuncOneArg(rollupScrapeInterval)},
        {"share_eq_over_time", newRollupAvgFilterFactory(countFilterEQ)},
        {"share_gt_over_time", newRollupAvgFilterFactory(countFilterGT)},
        {"share_le_over_time", newRollupAvgFilterFactory(countFilterLE)},
        {"stale_samples_over_time", newRollupFuncOneArg(rollupStaleSamples)},
        {"stddev_over_time", newRollupFuncOneArg(rollupStddev)},
        {"stdvar_over_time", newRollupFuncOneArg(rollupStdvar)},
        {"sum_eq_over_time", newRollupFilterFactory(sumFilterEQ)},
        {"sum_gt_over_time", newRollupFilterFactory(sumFilterGT)},
        {"sum_le_over_time", newRollupFilterFactory(sumFilterLE)},
        {"sum_over_time", newRollupFuncOneArg(rollupSum)},
        {"sum2_over_time", newRollupFuncOneArg(rollupSum2)},
        {"tfirst_over_time", newRollupFuncOneArg(rollupTfirst)},
        /// `timestamp` function must return timestamp for the last datapoint on the current window
        /// in order to properly handle offset and timestamps unaligned to the current step.
        {"timestamp", newRollupFuncOneArg(rollupTlast)},
        {"timestamp_with_name", newRollupFuncOneArg(rollupTlast)},
        {"tlast_change_over_time", newRollupFuncOneArg(rollupTlastChange)},
        {"tlast_over_time", newRollupFuncOneArg(rollupTlast)},
        {"tmax_over_time", newRollupFuncOneArg(rollupTmax)},
        {"tmin_over_time", newRollupFuncOneArg(rollupTmin)},
        {"zscore_over_time", newRollupFuncOneArg(rollupZScoreOverTime)},
    };
    return funcs;
}

template <typename... Names>
bool isIn(std::string_view name, Names... names)
{
    return ((name == names) || ...);
}

/// `rollupFuncsCanAdjustWindow`
bool rollupFuncCanAdjustWindow(std::string_view name)
{
    return isIn(
        name,
        "default_rollup",
        "deriv",
        "deriv_fast",
        "ideriv",
        "irate",
        "rate",
        "rate_over_sum",
        "rollup",
        "rollup_candlestick",
        "rollup_deriv",
        "rollup_rate",
        "rollup_scrape_interval",
        "scrape_interval",
        "timestamp");
}

/// `rollupFuncsSamplesScannedPerCall`
int rollupFuncSamplesScannedPerCall(std::string_view name)
{
    static const std::unordered_map<std::string_view, int> map = {
        {"absent_over_time", 1},
        {"count_over_time", 1},
        {"default_rollup", 1},
        {"delta", 2},
        {"delta_prometheus", 2},
        {"deriv_fast", 2},
        {"first_over_time", 1},
        {"idelta", 2},
        {"ideriv", 2},
        {"increase", 2},
        {"increase_prometheus", 2},
        {"increase_pure", 2},
        {"irate", 2},
        {"lag", 1},
        {"last_over_time", 1},
        {"lifetime", 2},
        {"present_over_time", 1},
        {"rate", 2},
        {"rate_prometheus", 2},
        {"scrape_interval", 2},
        {"tfirst_over_time", 1},
        {"timestamp", 1},
        {"timestamp_with_name", 1},
        {"tlast_over_time", 1},
    };
    auto it = map.find(name);
    return it == map.end() ? 0 : it->second;
}

std::vector<String> getRollupAggrFuncNames(const Expr & expr_)
{
    const Expr * expr = &expr_;
    if (const auto * afe = expr->as<AggrFuncExpr>())
    {
        /// This is for incremental aggregate function case: `sum(aggr_over_time(...))`.
        /// See aggr_incremental.go for details.
        expr = afe->args.at(0).get();
    }
    const auto * fe = expr->as<FuncExpr>();
    if (!fe)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected expression; want metricsql.FuncExpr; value: {}", exprString(*expr));
    if (fe->name != "aggr_over_time")
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected function name: {}; want `aggr_over_time`", GoCompat::quote(fe->name));
    if (fe->args.size() != 2)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args to aggr_over_time(); got {}; want {}", fe->args.size(), 2);
    const Expr & arg = *fe->args[0];
    std::vector<String> aggr_func_names;
    if (const auto * se = arg.as<StringExpr>())
    {
        aggr_func_names.push_back(se->s);
    }
    else
    {
        const auto * list = arg.as<FuncExpr>();
        if (!list || !list->name.empty())
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "{} cannot be passed to aggr_over_time(); expecting quoted aggregate function name or a list of quoted aggregate function names",
                exprString(arg));
        for (const auto & e : list->args)
        {
            const auto * name = e->as<StringExpr>();
            if (!name)
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "{} cannot be passed here; expecting quoted aggregate function name", exprString(*e));
            aggr_func_names.push_back(name->s);
        }
    }
    if (aggr_func_names.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "aggr_over_time() must contain at least a single aggregate function name");
    for (const auto & s : aggr_func_names)
    {
        if (!getRollupAggrFunc(s, false))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "{} cannot be used in `aggr_over_time` function; expecting quoted aggregate function name",
                GoCompat::quote(s));
    }
    return aggr_func_names;
}

/// `getRollupTag` returns the possible second arg from the expr.
///
/// The expr can have the following forms:
/// - rollup_func(q, tag)
/// - aggr_func(rollup_func(q, tag)) - this form is used during incremental aggregate calculations
String getRollupTag(const Expr & expr_)
{
    const Expr * expr = &expr_;
    if (const auto * af = expr->as<AggrFuncExpr>())
    {
        /// Extract rollup_func() from aggr_func(rollup_func(q, tag)).
        if (af->args.size() != 1)
            throw Exception(
                ErrorCodes::LOGICAL_ERROR, "BUG: unexpected number of args to {}; got {}; want 1", exprString(*af), af->args.size());
        expr = af->args[0].get();
    }
    const auto * fe = expr->as<FuncExpr>();
    if (!fe)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected expression; want *metricsql.FuncExpr; value: {}", exprString(*expr));
    if (fe->args.size() < 2)
        return "";
    if (fe->args.size() != 2)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected number of args; got {}; want {}", fe->args.size(), 2);
    const Expr & arg = *fe->args[1];
    const auto * se = arg.as<StringExpr>();
    if (!se)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected rollup tag type: {}; expecting string", exprString(arg));
    if (se->s.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "rollup tag cannot be empty");
    return se->s;
}


/// ---- `rollupConfig.doInternal` ----

size_t binarySearchInt64(std::span<const Int64> a, Int64 v)
{
    /// Copy-pasted sort.Search from https://golang.org/src/sort/search.go?s=2246:2286#L49
    size_t i = 0;
    size_t j = a.size();
    while (i < j)
    {
        size_t h = (i + j) >> 1;
        if (h < a.size() && a[h] < v)
            i = h + 1;
        else
            j = h;
    }
    return i;
}

Int64 seekFirstTimestampIdxAfter(std::span<const Int64> timestamps, Int64 seek_timestamp, Int64 n_hint)
{
    if (timestamps.empty() || timestamps[0] > seek_timestamp)
        return 0;
    Int64 len = static_cast<Int64>(timestamps.size());
    Int64 start_idx = std::max<Int64>(n_hint - 2, 0);
    if (start_idx >= len)
        start_idx = len - 1;
    Int64 end_idx = std::min<Int64>(n_hint + 2, len);
    if (start_idx > 0 && timestamps[start_idx] <= seek_timestamp)
    {
        timestamps = timestamps.subspan(start_idx);
        end_idx -= start_idx;
    }
    else
    {
        start_idx = 0;
    }
    if (end_idx < static_cast<Int64>(timestamps.size()) && timestamps[end_idx] > seek_timestamp)
        timestamps = timestamps.first(end_idx);
    if (timestamps.size() < 16)
    {
        /// Fast path: the number of timestamps to search is small, so scan them all.
        for (size_t i = 0; i < timestamps.size(); ++i)
        {
            if (timestamps[i] > seek_timestamp)
                return start_idx + static_cast<Int64>(i);
        }
        return start_idx + static_cast<Int64>(timestamps.size());
    }
    /// Slow path: too big len(timestamps), so use binary search.
    size_t i = binarySearchInt64(timestamps, seek_timestamp + 1);
    return start_idx + static_cast<Int64>(i);
}

UInt64 doInternal(
    const RollupConfig & rc,
    std::vector<Float64> & dst_values,
    TimeseriesMap * tsm,
    std::span<const Float64> values,
    std::span<const Int64> timestamps)
{
    /// Sanity checks.
    if (rc.step <= 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: Step must be bigger than 0; got {}", rc.step);
    if (rc.start > rc.end)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: Start cannot exceed End; got {} vs {}", rc.start, rc.end);
    if (rc.window < 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: Window must be non-negative; got {}", rc.window);
    validateMaxPointsPerSeries(rc.start, rc.end, rc.step, rc.max_points_per_series);

    const Timestamps & rc_timestamps = *rc.timestamps;
    dst_values.reserve(dst_values.size() + rc_timestamps.size());

    /// Set maxPrevInterval for subsequent rfa.prevValue calculations in rollupFunc:
    /// For instant queries, use rc.Step directly as maxPrevInterval.
    /// For range queries, estimate the scrape interval from raw sample timestamps (using the 0.6 quantile of the last 20 intervals)
    /// and slightly inflate the scrape interval to set maxPrevInterval, allowing for some tolerance to jitter.
    Int64 max_prev_interval = rc.step;
    if (rc.start < rc.end)
    {
        Int64 scrape_interval = getScrapeInterval(timestamps, rc.step);
        max_prev_interval = getMaxPrevInterval(scrape_interval);
    }

    if (rc.lookback_delta > 0 && max_prev_interval > rc.lookback_delta)
        max_prev_interval = rc.lookback_delta;
    if (rc.settings)
    {
        Int64 msi = rc.settings->min_staleness_interval;
        if (msi > 0 && max_prev_interval < msi)
            max_prev_interval = msi;
    }
    Int64 window = rc.window;
    /// Adjust lookbehind window only if it isn't set explicitly, e.g. rate(foo).
    /// In the case of missing lookbehind window it should be adjusted in order to return non-empty graph
    /// when the window doesn't cover at least two raw samples (this is what most users expect).
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/3483
    if (window <= 0)
    {
        window = rc.step;
        if (rc.may_adjust_window && window < max_prev_interval)
            window = max_prev_interval;
        /// Artificial window cannot exceed explicit rc.LookbackDelta, see https://github.com/VictoriaMetrics/VictoriaMetrics/issues/784
        if (rc.is_default_rollup && rc.lookback_delta > 0 && window > rc.lookback_delta)
            window = rc.lookback_delta;
    }
    RollupFuncArg rfa;
    rfa.idx = 0;
    rfa.window = window;
    rfa.tsm = tsm;

    size_t i = 0;
    size_t j = 0;
    Int64 ni = 0;
    Int64 nj = 0;
    const RollupFunc & f = rc.func;
    UInt64 samples_scanned = values.size();
    UInt64 samples_scanned_per_call = static_cast<UInt64>(rc.samples_scanned_per_call);
    for (Int64 t_end : rc_timestamps)
    {
        Int64 t_start = t_end - window;
        ni = seekFirstTimestampIdxAfter(timestamps.subspan(i), t_start, ni);
        i += ni;
        if (j < i)
            j = i;
        nj = seekFirstTimestampIdxAfter(timestamps.subspan(j), t_end, nj);
        j += nj;

        rfa.prev_value = nan;
        rfa.prev_timestamp = t_start - max_prev_interval;
        if (i < timestamps.size() && i > 0 && timestamps[i - 1] > rfa.prev_timestamp)
        {
            rfa.prev_value = values[i - 1];
            rfa.prev_timestamp = timestamps[i - 1];
        }
        rfa.values = values.subspan(i, j - i);
        rfa.timestamps = timestamps.subspan(i, j - i);
        rfa.real_prev_value = nan;
        if (i > 0)
        {
            Float64 prev_value = values[i - 1];
            Int64 prev_timestamp = timestamps[i - 1];
            /// Set realPrevValue if rc.LookbackDelta == 0 or if distance between datapoint in prev interval
            /// and first datapoint in this interval doesn't exceed LookbackDelta.
            Int64 curr_timestamp = t_start;
            if (!rfa.timestamps.empty())
                curr_timestamp = rfa.timestamps[0];
            if (rc.lookback_delta == 0 || (curr_timestamp - prev_timestamp) < rc.lookback_delta)
                rfa.real_prev_value = prev_value;
        }
        if (j < values.size())
            rfa.real_next_value = values[j];
        else
            rfa.real_next_value = nan;
        rfa.curr_timestamp = t_end;
        Float64 value = f(rfa);
        ++rfa.idx;
        if (samples_scanned_per_call > 0)
            samples_scanned += samples_scanned_per_call;
        else
            samples_scanned += rfa.values.size();
        dst_values.push_back(value);
    }
    return samples_scanned;
}

}


/// ---- rollup.go section of Common.h ----

bool needSilenceIntervalForRollupFunc(std::string_view func_name)
{
    /// Functions, which need the previous sample before the lookbehind window for proper calculations.
    return isIn(
        func_name,
        "ascent_over_time",
        "changes",
        "decreases_over_time",
        /// The default_rollup implicitly relies on the previous samples in order to fill gaps.
        "default_rollup",
        "delta",
        "deriv_fast",
        "descent_over_time",
        "idelta",
        "ideriv",
        "increase",
        "increase_pure",
        "increases_over_time",
        "integrate",
        "irate",
        "lag",
        "lifetime",
        "rate",
        "resets",
        "rollup",
        "rollup_candlestick",
        "rollup_delta",
        "rollup_deriv",
        "rollup_increase",
        "rollup_rate",
        "rollup_scrape_interval",
        "scrape_interval",
        "tlast_change_over_time");
}

bool rollupFuncKeepsMetricName(std::string_view func_name)
{
    /// These functions don't change physical meaning of input time series, so they don't drop metric name.
    return isIn(
        func_name,
        "avg_over_time",
        "default_rollup",
        "first_over_time",
        "geomean_over_time",
        "hoeffding_bound_lower",
        "hoeffding_bound_upper",
        "holt_winters",
        "iqr_over_time",
        "last_over_time",
        "max_over_time",
        "median_over_time",
        "min_over_time",
        "mode_over_time",
        "predict_linear",
        "quantile_over_time",
        "quantiles_over_time",
        "rollup",
        "rollup_candlestick",
        "timestamp_with_name");
}

bool rollupFuncRemovesCounterResets(std::string_view func_name)
{
    return isIn(
        func_name,
        "increase",
        "increase_prometheus",
        "increase_pure",
        "irate",
        "rate",
        "rate_prometheus",
        "rollup_increase",
        "rollup_rate");
}

std::optional<RollupFunc> getRollupAggrFunc(std::string_view name, bool use_fma)
{
    static const std::unordered_map<std::string_view, Float64 (*)(RollupFuncArg &)> funcs = {
        {"absent_over_time", rollupAbsent},
        {"ascent_over_time", rollupAscentOverTime},
        {"avg_over_time", rollupAvg},
        {"changes", rollupChanges},
        {"count_over_time", rollupCount},
        {"decreases_over_time", rollupDecreases},
        {"default_rollup", rollupDefault},
        {"delta", rollupDelta},
        {"deriv", rollupDerivSlow},
        {"deriv_fast", rollupDerivFast},
        {"descent_over_time", rollupDescentOverTime},
        {"distinct_over_time", rollupDistinct},
        {"first_over_time", rollupFirst},
        {"idelta", rollupIdelta},
        {"ideriv", rollupIderiv},
        {"increase", rollupDelta},
        {"increase_pure", rollupIncreasePure},
        {"increases_over_time", rollupIncreases},
        {"integrate", rollupIntegrate},
        {"irate", rollupIderiv},
        {"iqr_over_time", rollupOutlierIQR},
        {"lag", rollupLag},
        {"last_over_time", rollupLast},
        {"lifetime", rollupLifetime},
        {"mad_over_time", rollupMAD},
        {"max_over_time", rollupMax},
        {"median_over_time", rollupMedian},
        {"min_over_time", rollupMin},
        {"mode_over_time", rollupModeOverTime},
        {"present_over_time", rollupPresent},
        {"range_over_time", rollupRange},
        {"rate", rollupDerivFast},
        {"rate_over_sum", rollupRateOverSum},
        {"resets", rollupResets},
        {"scrape_interval", rollupScrapeInterval},
        {"stale_samples_over_time", rollupStaleSamples},
        {"stddev_over_time", rollupStddev},
        {"stdvar_over_time", rollupStdvar},
        {"sum_over_time", rollupSum},
        {"sum2_over_time", rollupSum2},
        {"tfirst_over_time", rollupTfirst},
        {"timestamp", rollupTlast},
        {"timestamp_with_name", rollupTlast},
        {"tlast_change_over_time", rollupTlastChange},
        {"tlast_over_time", rollupTlast},
        {"tmax_over_time", rollupTmax},
        {"tmin_over_time", rollupTmin},
        {"zscore_over_time", rollupZScoreOverTime},
    };
    if (name == "geomean_over_time")
        return RollupFunc([use_fma](RollupFuncArg & rfa) { return rollupGeomean(rfa, use_fma); });
    auto it = funcs.find(name);
    if (it == funcs.end())
        return std::nullopt;
    return RollupFunc(it->second);
}

const NewRollupFunc * getRollupFunc(std::string_view func_name)
{
    const auto & funcs = rollupFuncs();
    auto it = funcs.find(GoCompat::toLower(func_name));
    if (it == funcs.end())
        return nullptr;
    return &it->second;
}

RollupConfigs getRollupConfigs(
    std::string_view func_name_,
    const RollupFunc & rf,
    const Expr & expr,
    Int64 start,
    Int64 end,
    Int64 step,
    Int64 max_points_per_series,
    Int64 window,
    Int64 lookback_delta,
    const TimestampsPtr & shared_timestamps,
    const EvalConfig & ec)
{
    using PreFunc = std::function<void(std::span<Float64> values, std::span<const Int64> timestamps)>;
    PreFunc pre_func = [](std::span<Float64>, std::span<const Int64>) {};
    String func_name = GoCompat::toLower(func_name_);
    bool use_fma = ec.settings->exp_with_fma;

    Int64 staleness_interval = lookback_delta;
    if (staleness_interval != 0)
    {
        /// If stalenessInterval was set, it should additionally account for [window] range to cover following cases:
        /// * window > stalenessInterval, see https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8342
        /// * window captures prevValue in doInternal while removeCounterResets does not,
        ///   see https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8935#issuecomment-3000735468
        staleness_interval += window;
    }

    if (rollupFuncRemovesCounterResets(func_name))
    {
        pre_func = [staleness_interval](std::span<Float64> values, std::span<const Int64> timestamps)
        { removeCounterResets(values, timestamps, staleness_interval); };
    }
    int samples_scanned_per_call = rollupFuncSamplesScannedPerCall(func_name);
    auto new_rollup_config = [&](RollupFunc f, String tag_value)
    {
        auto rc = std::make_shared<RollupConfig>();
        rc->tag_value = std::move(tag_value);
        rc->func = std::move(f);
        rc->start = start;
        rc->end = end;
        rc->step = step;
        rc->window = window;
        rc->max_points_per_series = max_points_per_series;
        rc->may_adjust_window = rollupFuncCanAdjustWindow(func_name);
        rc->lookback_delta = lookback_delta;
        rc->timestamps = shared_timestamps;
        rc->is_default_rollup = func_name == "default_rollup";
        rc->samples_scanned_per_call = samples_scanned_per_call;
        rc->settings = ec.settings;
        return rc;
    };

    auto append_rollup_configs = [&](std::vector<RollupConfigPtr> & dst)
    {
        String tag;
        try
        {
            tag = getRollupTag(expr);
        }
        catch (Exception & e)
        {
            rethrowWithPrefix(e, "invalid args for " + exprString(expr));
        }
        if (tag == "min")
            dst.push_back(new_rollup_config(rollupMin, ""));
        else if (tag == "max")
            dst.push_back(new_rollup_config(rollupMax, ""));
        else if (tag == "avg")
            dst.push_back(new_rollup_config(rollupAvg, ""));
        else if (tag.empty())
        {
            dst.push_back(new_rollup_config(rollupMin, "min"));
            dst.push_back(new_rollup_config(rollupMax, "max"));
            dst.push_back(new_rollup_config(rollupAvg, "avg"));
        }
        else
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "unexpected second arg for {}: {}; want `min`, `max` or `avg`",
                exprString(expr),
                GoCompat::quote(tag));
    };

    std::vector<RollupConfigPtr> rcs;
    if (func_name == "rollup")
    {
        append_rollup_configs(rcs);
    }
    else if (func_name == "rollup_rate" || func_name == "rollup_deriv")
    {
        PreFunc pre_func_prev = pre_func;
        pre_func = [pre_func_prev](std::span<Float64> values, std::span<const Int64> timestamps)
        {
            pre_func_prev(values, timestamps);
            derivValues(values, timestamps);
        };
        append_rollup_configs(rcs);
    }
    else if (func_name == "rollup_increase" || func_name == "rollup_delta")
    {
        PreFunc pre_func_prev = pre_func;
        pre_func = [pre_func_prev](std::span<Float64> values, std::span<const Int64> timestamps)
        {
            pre_func_prev(values, timestamps);
            deltaValues(values);
        };
        append_rollup_configs(rcs);
    }
    else if (func_name == "rollup_candlestick")
    {
        String tag;
        try
        {
            tag = getRollupTag(expr);
        }
        catch (Exception & e)
        {
            rethrowWithPrefix(e, "invalid args for " + exprString(expr));
        }
        if (tag == "open")
            rcs.push_back(new_rollup_config(rollupOpen, "open"));
        else if (tag == "close")
            rcs.push_back(new_rollup_config(rollupClose, "close"));
        else if (tag == "low")
            rcs.push_back(new_rollup_config(rollupLow, "low"));
        else if (tag == "high")
            rcs.push_back(new_rollup_config(rollupHigh, "high"));
        else if (tag.empty())
        {
            rcs.push_back(new_rollup_config(rollupOpen, "open"));
            rcs.push_back(new_rollup_config(rollupClose, "close"));
            rcs.push_back(new_rollup_config(rollupLow, "low"));
            rcs.push_back(new_rollup_config(rollupHigh, "high"));
        }
        else
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "unexpected second arg for {}: {}; want `min`, `max` or `avg`",
                exprString(expr),
                GoCompat::quote(tag));
    }
    else if (func_name == "rollup_scrape_interval")
    {
        PreFunc pre_func_prev = pre_func;
        pre_func = [pre_func_prev](std::span<Float64> values, std::span<const Int64> timestamps)
        {
            pre_func_prev(values, timestamps);
            /// Calculate intervals in seconds between samples.
            Float64 ts_secs_prev = nan;
            for (size_t i = 0; i < timestamps.size(); ++i)
            {
                Float64 ts_secs = static_cast<Float64>(timestamps[i]) / 1000;
                values[i] = ts_secs - ts_secs_prev;
                ts_secs_prev = ts_secs;
            }
            if (values.size() > 1)
            {
                /// Overwrite the first NaN interval with the second interval,
                /// So min, max and avg rollups could be calculated properly, since they don't expect to receive NaNs.
                values[0] = values[1];
            }
        };
        append_rollup_configs(rcs);
    }
    else if (func_name == "aggr_over_time")
    {
        std::vector<String> aggr_func_names;
        try
        {
            aggr_func_names = getRollupAggrFuncNames(expr);
        }
        catch (Exception & e)
        {
            rethrowWithPrefix(e, "invalid args to " + exprString(expr));
        }
        for (const auto & aggr_func_name : aggr_func_names)
        {
            if (rollupFuncRemovesCounterResets(aggr_func_name))
            {
                /// There is no need to save the previous preFunc, since it is either empty or the same.
                pre_func = [staleness_interval](std::span<Float64> values, std::span<const Int64> timestamps)
                { removeCounterResets(values, timestamps, staleness_interval); };
            }
            rcs.push_back(new_rollup_config(*getRollupAggrFunc(aggr_func_name, use_fma), aggr_func_name));
        }
    }
    else
    {
        rcs.push_back(new_rollup_config(rf, ""));
    }
    return RollupConfigs{std::move(pre_func), std::move(rcs)};
}

UInt64 RollupConfig::doRollup(std::vector<Float64> & dst_values, std::span<const Float64> values, std::span<const Int64> timestamps_) const
{
    return doInternal(*this, dst_values, nullptr, values, timestamps_);
}

UInt64 RollupConfig::doTimeseriesMap(TimeseriesMap & tsm, std::span<const Float64> values, std::span<const Int64> timestamps_) const
{
    std::vector<Float64> dst_values;
    return doInternal(*this, dst_values, &tsm, values, timestamps_);
}

void TimeseriesMap::appendTimeseriesTo(TimeseriesList & dst) const
{
    for (const auto & [label_value, ts] : m)
        dst.push_back(ts);
}

Timeseries & TimeseriesMap::getOrCreateTimeseries(std::string_view label_name, std::string_view label_value)
{
    String key{label_value};
    auto it = index.find(key);
    if (it != index.end())
        return *m[it->second].second;
    auto ts = copyTimeseriesShallowTimestamps(*origin);
    ts->metric_name.removeTag(label_name);
    ts->metric_name.addTag(label_name, label_value);
    index.emplace(key, m.size());
    m.emplace_back(std::move(key), ts);
    return *ts;
}

std::unique_ptr<TimeseriesMap>
newTimeseriesMap(std::string_view func_name_, bool keep_metric_names, const TimestampsPtr & shared_timestamps, const MetricName & mn_src)
{
    String func_name = GoCompat::toLower(func_name_);
    if (!isIn(func_name, "histogram_over_time", "quantiles_over_time", "count_values_over_time"))
        return nullptr;

    auto origin = std::make_shared<Timeseries>();
    origin->metric_name = mn_src;
    if (!keep_metric_names && !rollupFuncKeepsMetricName(func_name))
        origin->metric_name.resetMetricGroup();
    origin->timestamps = shared_timestamps;
    origin->values.assign(shared_timestamps->size(), nan);
    auto tsm = std::make_unique<TimeseriesMap>();
    tsm->origin = std::move(origin);
    return tsm;
}

Float64 rollupDefault(RollupFuncArg & rfa)
{
    auto values = rfa.values;
    if (values.empty())
    {
        /// Do not take into account rfa.prevValue, since it may lead
        /// to inconsistent results comparing to Prometheus on broken time series
        /// with irregular data points.
        return nan;
    }
    /// Intentionally do not skip the possible last Prometheus staleness mark.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/1526 .
    return values.back();
}

std::vector<Float64> getScalar(const TimeseriesList & arg, int arg_num)
{
    if (arg.size() != 1)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "arg #{} must be a scalar", arg_num + 1);
    return arg[0]->values;
}

std::vector<Float64> getScalar(const RollupArg & arg, int arg_num)
{
    const auto * ts = std::get_if<TimeseriesList>(&arg);
    if (!ts)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "arg #{} must be a scalar", arg_num + 1);
    return getScalar(*ts, arg_num);
}

Int64 getIntNumber(const TimeseriesList & arg, int arg_num)
{
    auto v = getScalar(arg, arg_num);
    Int64 n = 0;
    if (!v.empty())
        n = floatToIntBounded(v[0]);
    return n;
}

Int64 getIntNumber(const RollupArg & arg, int arg_num)
{
    auto v = getScalar(arg, arg_num);
    Int64 n = 0;
    if (!v.empty())
        n = floatToIntBounded(v[0]);
    return n;
}

String getString(const TimeseriesList & tss, int arg_num)
{
    if (tss.size() != 1)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "arg #{} must be a string", arg_num + 1);
    const auto & ts = *tss[0];
    for (Float64 v : ts.values)
    {
        if (!isNaN(v))
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "arg #{} must be a string", arg_num + 1);
    }
    return ts.metric_name.metric_group;
}

Float64 stddev(std::span<const Float64> values)
{
    Float64 v = stdvar(values);
    return GoCompat::sqrt(v);
}

Float64 stdvar(std::span<const Float64> values)
{
    /// See `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation
    if (values.empty())
        return nan;
    if (values.size() == 1)
    {
        /// Fast path.
        return 0;
    }
    Float64 avg = 0;
    Float64 count = 0;
    Float64 q = 0;
    for (Float64 v : values)
    {
        if (isNaN(v))
            continue;
        ++count;
        Float64 avg_new = avg + (v - avg) / count;
        q += (v - avg) * (v - avg_new);
        avg = avg_new;
    }
    if (count == 0)
        return nan;
    return q / count;
}

Float64 mad(std::span<const Float64> values)
{
    /// See https://en.wikipedia.org/wiki/Median_absolute_deviation
    Float64 median = quantile(0.5, values);
    std::vector<Float64> ds;
    ds.reserve(values.size());
    for (Float64 v : values)
        ds.push_back(GoCompat::abs(v - median));
    return quantile(0.5, ds);
}

std::pair<Float64, Float64> linearRegression(std::span<const Float64> values, std::span<const Int64> timestamps, Int64 intercept_time)
{
    if (values.empty())
        return {nan, nan};
    if (areConstValues(values))
        return {values[0], 0};

    /// See https://en.wikipedia.org/wiki/Simple_linear_regression#Numerical_example
    Float64 v_sum = 0;
    Float64 t_sum = 0;
    Float64 tv_sum = 0;
    Float64 tt_sum = 0;
    Int64 n = 0;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (isNaN(v))
            continue;
        Float64 dt = static_cast<Float64>(timestamps[i] - intercept_time) / 1e3;
        v_sum += v;
        t_sum += dt;
        tv_sum += dt * v;
        tt_sum += dt * dt;
        ++n;
    }
    if (n == 0)
        return {nan, nan};
    Float64 k = 0;
    Float64 t_diff = tt_sum - t_sum * t_sum / static_cast<Float64>(n);
    if (GoCompat::abs(t_diff) >= 1e-6)
    {
        /// Prevent from incorrect division for too small tDiff values.
        k = (tv_sum - t_sum * v_sum / static_cast<Float64>(n)) / t_diff;
    }
    Float64 v = v_sum / static_cast<Float64>(n) - k * t_sum / static_cast<Float64>(n);
    return {v, k};
}


/// ---- Rollup.h ----

void removeCounterResets(std::span<Float64> values, std::span<const Int64> timestamps, Int64 max_staleness_interval)
{
    /// There is no need in handling NaNs here, since they are impossible on values from vmstorage.
    if (values.empty())
        return;
    Float64 correction = 0;
    Float64 prev_value = values[0];
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        Float64 d = v - prev_value;
        if (d < 0)
        {
            if ((-d * 8) < prev_value)
            {
                /// This is likely a partial counter reset.
                /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/2787
                correction += prev_value - v;
            }
            else
            {
                correction += prev_value;
            }
        }
        if (i > 0 && max_staleness_interval > 0)
        {
            Int64 gap = timestamps[i] - timestamps[i - 1];
            if (gap > max_staleness_interval)
            {
                /// Reset correction if gap between samples exceeds staleness interval.
                /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8072
                correction = 0;
                prev_value = v;
                continue;
            }
        }
        prev_value = v;
        values[i] = v + correction;
        /// Check again, there could be precision error in float operations,
        /// see https://github.com/VictoriaMetrics/VictoriaMetrics/issues/5571
        if (i > 0 && values[i] < values[i - 1])
            values[i] = values[i - 1];
    }
}

void deltaValues(std::span<Float64> values)
{
    /// There is no need in handling NaNs here, since they are impossible on values from vmstorage.
    if (values.empty())
        return;
    Float64 prev_delta = 0;
    Float64 prev_value = values[0];
    for (size_t i = 0; i + 1 < values.size(); ++i)
    {
        Float64 v = values[i + 1];
        prev_delta = v - prev_value;
        values[i] = prev_delta;
        prev_value = v;
    }
    values[values.size() - 1] = prev_delta;
}

void derivValues(std::span<Float64> values, std::span<const Int64> timestamps)
{
    /// There is no need in handling NaNs here, since they are impossible on values from vmstorage.
    if (values.empty())
        return;
    Float64 prev_deriv = 0;
    Float64 prev_value = values[0];
    Int64 prev_ts = timestamps[0];
    for (size_t i = 0; i + 1 < values.size(); ++i)
    {
        Float64 v = values[i + 1];
        Int64 ts = timestamps[i + 1];
        if (ts == prev_ts)
        {
            /// Use the previous value for duplicate timestamps.
            values[i] = prev_deriv;
            continue;
        }
        Float64 dt = static_cast<Float64>(ts - prev_ts) / 1e3;
        prev_deriv = (v - prev_value) / dt;
        values[i] = prev_deriv;
        prev_value = v;
        prev_ts = ts;
    }
    values[values.size() - 1] = prev_deriv;
}

Int64 getScrapeInterval(std::span<const Int64> timestamps, Int64 default_interval)
{
    if (timestamps.size() < 2)
    {
        /// Can't calculate scrape interval with less than 2 timestamps.
        return default_interval;
    }

    /// Estimate scrape interval as 0.6 quantile of the last 20 intervals.
    Int64 ts_prev = timestamps.back();
    timestamps = timestamps.first(timestamps.size() - 1);
    if (timestamps.size() > 20)
        timestamps = timestamps.last(20);
    std::vector<Float64> intervals;
    intervals.reserve(timestamps.size());
    for (size_t i = timestamps.size(); i-- > 0;)
    {
        intervals.push_back(static_cast<Float64>(ts_prev - timestamps[i]));
        ts_prev = timestamps[i];
    }
    Int64 scrape_interval = GoCompat::float64ToInt64(quantile(0.6, intervals));
    if (scrape_interval <= 0)
        return default_interval;
    return scrape_interval;
}

Int64 getMaxPrevInterval(Int64 scrape_interval)
{
    /// Increase scrapeInterval more for smaller scrape intervals in order to hide possible gaps
    /// when high jitter is present.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/139 .
    if (scrape_interval <= 2 * 1000)
        return scrape_interval + 4 * scrape_interval;
    if (scrape_interval <= 4 * 1000)
        return scrape_interval + 2 * scrape_interval;
    if (scrape_interval <= 8 * 1000)
        return scrape_interval + scrape_interval;
    if (scrape_interval <= 16 * 1000)
        return scrape_interval + scrape_interval / 2;
    if (scrape_interval <= 32 * 1000)
        return scrape_interval + scrape_interval / 4;
    return scrape_interval + scrape_interval / 8;
}

Float64 rollupOutlierIQR(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    /// See Outliers section at https://en.wikipedia.org/wiki/Interquartile_range
    auto values = rfa.values;
    if (values.size() < 2)
        return nan;
    auto qs = quantiles(iqr_phis, values);
    Float64 q25 = qs[0];
    Float64 q75 = qs[1];
    Float64 iqr = 1.5 * (q75 - q25);

    Float64 v = values.back();
    if (v > q75 + iqr || v < q25 - iqr)
        return v;
    return nan;
}

Float64 rollupMAD(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    return mad(rfa.values);
}

Float64 rollupAvg(RollupFuncArg & rfa)
{
    /// Do not use `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation,
    /// since it is slower and has no significant benefits in precision.

    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
    {
        /// Do not take into account rfa.prevValue, since it may lead
        /// to inconsistent results comparing to Prometheus on broken time series
        /// with irregular data points.
        return nan;
    }
    Float64 sum = 0;
    for (Float64 v : values)
        sum += v;
    return sum / static_cast<Float64>(values.size());
}

Float64 rollupMin(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Float64 min_value = values[0];
    for (Float64 v : values)
    {
        if (v < min_value)
            min_value = v;
    }
    return min_value;
}

Float64 rollupMax(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Float64 max_value = values[0];
    for (Float64 v : values)
    {
        if (v > max_value)
            max_value = v;
    }
    return max_value;
}

Float64 rollupMedian(RollupFuncArg & rfa)
{
    return quantile(0.5, rfa.values);
}

Float64 rollupTmin(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    auto timestamps = rfa.timestamps;
    if (values.empty())
        return nan;
    Float64 min_value = values[0];
    Int64 min_timestamp = timestamps[0];
    for (size_t i = 0; i < values.size(); ++i)
    {
        /// Get the last timestamp for the minimum value as most users expect.
        if (values[i] <= min_value)
        {
            min_value = values[i];
            min_timestamp = timestamps[i];
        }
    }
    return static_cast<Float64>(min_timestamp) / 1e3;
}

Float64 rollupTmax(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    auto timestamps = rfa.timestamps;
    if (values.empty())
        return nan;
    Float64 max_value = values[0];
    Int64 max_timestamp = timestamps[0];
    for (size_t i = 0; i < values.size(); ++i)
    {
        /// Get the last timestamp for the maximum value as most users expect.
        if (values[i] >= max_value)
        {
            max_value = values[i];
            max_timestamp = timestamps[i];
        }
    }
    return static_cast<Float64>(max_timestamp) / 1e3;
}

Float64 rollupTfirst(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto timestamps = rfa.timestamps;
    if (timestamps.empty())
        return nan;
    return static_cast<Float64>(timestamps[0]) / 1e3;
}

Float64 rollupTlast(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto timestamps = rfa.timestamps;
    if (timestamps.empty())
        return nan;
    return static_cast<Float64>(timestamps.back()) / 1e3;
}

Float64 rollupTlastChange(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    auto timestamps = rfa.timestamps;
    Float64 last_value = values.back();
    values = values.first(values.size() - 1);
    for (size_t i = values.size(); i-- > 0;)
    {
        if (values[i] != last_value)
            return static_cast<Float64>(timestamps[i + 1]) / 1e3;
    }
    if (isNaN(rfa.prev_value) || rfa.prev_value != last_value)
        return static_cast<Float64>(timestamps[0]) / 1e3;
    return nan;
}

Float64 rollupSum(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Float64 sum = 0;
    for (Float64 v : values)
        sum += v;
    return sum;
}

Float64 rollupRateOverSum(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    if (rfa.timestamps.empty())
        return nan;
    Float64 sum = 0;
    for (Float64 v : rfa.values)
        sum += v;
    return sum / (static_cast<Float64>(rfa.window) / 1e3);
}

Float64 rollupRange(RollupFuncArg & rfa)
{
    Float64 max_v = rollupMax(rfa);
    Float64 min_v = rollupMin(rfa);
    return max_v - min_v;
}

Float64 rollupSum2(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Float64 sum2 = 0;
    for (Float64 v : values)
        sum2 += v * v;
    return sum2;
}

Float64 rollupGeomean(RollupFuncArg & rfa, bool use_fma)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Float64 p = 1.0;
    for (Float64 v : values)
        p *= v;
    return GoCompat::pow(p, 1 / static_cast<Float64>(values.size()), use_fma);
}

Float64 rollupAbsent(RollupFuncArg & rfa)
{
    if (rfa.values.empty())
        return 1;
    return nan;
}

Float64 rollupPresent(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    if (!rfa.values.empty())
        return 1;
    return nan;
}

Float64 rollupCount(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    if (rfa.values.empty())
        return nan;
    return static_cast<Float64>(rfa.values.size());
}

Float64 rollupStaleSamples(RollupFuncArg & rfa)
{
    auto values = rfa.values;
    if (values.empty())
        return nan;
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (isStaleNaN(v))
            ++n;
    }
    return static_cast<Float64>(n);
}

Float64 rollupStddev(RollupFuncArg & rfa)
{
    return stddev(rfa.values);
}

Float64 rollupStdvar(RollupFuncArg & rfa)
{
    return stdvar(rfa.values);
}

Float64 rollupIncreasePure(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        /// Assume the counter starts from 0.
        prev_value = 0;
        if (!isNaN(rfa.real_prev_value))
        {
            /// Assume that the value didn't change during the current gap if realPrevValue exists.
            prev_value = rfa.real_prev_value;
        }
    }
    if (values.empty())
    {
        /// Assume the counter didn't change since prevValue.
        return 0;
    }
    return values.back() - prev_value;
}

Float64 rollupDelta(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        if (!isNaN(rfa.real_prev_value))
        {
            /// Assume that the value didn't change during the current gap.
            /// This should fix high delta() and increase() values at the end of gaps.
            /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/894
            return values.back() - rfa.real_prev_value;
        }
        /// Assume that the previous non-existing value was 0
        /// only if the first value doesn't exceed too much the delta with the next value.
        ///
        /// This should prevent from improper increase() results for os-level counters
        /// such as cpu time or bytes sent over the network interface.
        /// These counters may start long ago before the first value appears in the db.
        ///
        /// This also should prevent from improper increase() results when a part of label values are changed
        /// without counter reset.
        Float64 d = 0;
        if (values.size() > 1)
            d = values[1] - values[0];
        else if (!isNaN(rfa.real_next_value))
            d = rfa.real_next_value - values[0];
        if (GoCompat::abs(values[0]) < 10 * (GoCompat::abs(d) + 1))
        {
            prev_value = 0;
        }
        else
        {
            prev_value = values[0];
            values = values.subspan(1);
        }
    }
    if (values.empty())
    {
        /// Assume that the value didn't change on the given interval.
        return 0;
    }
    return values.back() - prev_value;
}

Float64 rollupDeltaPrometheus(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    /// Just return the difference between the last and the first sample like Prometheus does.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/1962
    if (values.size() < 2)
        return nan;
    return values.back() - values[0];
}

Float64 rollupIdelta(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
    {
        if (isNaN(rfa.prev_value))
            return nan;
        /// Assume that the value didn't change on the given interval.
        return 0;
    }
    Float64 last_value = values.back();
    values = values.first(values.size() - 1);
    if (values.empty())
    {
        Float64 prev_value = rfa.prev_value;
        if (isNaN(prev_value))
        {
            /// Assume that the previous non-existing value was 0.
            return last_value;
        }
        return last_value - prev_value;
    }
    return last_value - values.back();
}

Float64 rollupDerivSlow(RollupFuncArg & rfa)
{
    /// Use linear regression like Prometheus does.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/73
    auto [_, k] = linearRegression(rfa.values, rfa.timestamps, rfa.curr_timestamp);
    return k;
}

Float64 rollupDerivFastPrometheus(RollupFuncArg & rfa)
{
    Float64 delta = rollupDeltaPrometheus(rfa);
    if (isNaN(delta) || rfa.window == 0)
        return nan;
    return delta / (static_cast<Float64>(rfa.window) / 1e3);
}

Float64 rollupDerivFast(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    auto timestamps = rfa.timestamps;
    Float64 prev_value = rfa.prev_value;
    Int64 prev_timestamp = rfa.prev_timestamp;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        if (values.size() == 1)
        {
            /// It is impossible to determine the duration during which the value changed
            /// from 0 to the current value, so just return nan.
            return nan;
        }
        prev_value = values[0];
        prev_timestamp = timestamps[0];
    }
    else if (values.empty())
    {
        /// Assume that the value didn't change on the given interval.
        return 0;
    }
    Float64 v_end = values.back();
    Int64 t_end = timestamps.back();
    Float64 dv = v_end - prev_value;
    Float64 dt = static_cast<Float64>(t_end - prev_timestamp) / 1e3;
    return dv / dt;
}

Float64 rollupIderiv(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    auto timestamps = rfa.timestamps;
    if (values.size() < 2)
    {
        if (values.empty())
            return nan;
        if (isNaN(rfa.prev_value))
        {
            /// It is impossible to determine the duration during which the value changed
            /// from 0 to the current value, so just return nan.
            return nan;
        }
        return (values[0] - rfa.prev_value) / (static_cast<Float64>(timestamps[0] - rfa.prev_timestamp) / 1e3);
    }
    Float64 v_end = values.back();
    Int64 t_end = timestamps.back();
    values = values.first(values.size() - 1);
    timestamps = timestamps.first(timestamps.size() - 1);
    /// Skip data points with duplicate timestamps.
    while (!timestamps.empty() && timestamps.back() >= t_end)
        timestamps = timestamps.first(timestamps.size() - 1);
    Int64 t_start;
    Float64 v_start;
    if (timestamps.empty())
    {
        if (isNaN(rfa.prev_value))
            return 0;
        t_start = rfa.prev_timestamp;
        v_start = rfa.prev_value;
    }
    else
    {
        t_start = timestamps.back();
        v_start = values[timestamps.size() - 1];
    }
    Float64 dv = v_end - v_start;
    Int64 dt = t_end - t_start;
    return dv / (static_cast<Float64>(dt) / 1e3);
}

Float64 rollupLifetime(RollupFuncArg & rfa)
{
    /// Calculate the duration between the first and the last data points.
    auto timestamps = rfa.timestamps;
    if (isNaN(rfa.prev_value))
    {
        if (timestamps.size() < 2)
            return nan;
        return static_cast<Float64>(timestamps.back() - timestamps[0]) / 1e3;
    }
    if (timestamps.empty())
        return nan;
    return static_cast<Float64>(timestamps.back() - rfa.prev_timestamp) / 1e3;
}

Float64 rollupLag(RollupFuncArg & rfa)
{
    /// Calculate the duration between the current timestamp and the last data point.
    auto timestamps = rfa.timestamps;
    if (timestamps.empty())
    {
        if (isNaN(rfa.prev_value))
            return nan;
        return static_cast<Float64>(rfa.curr_timestamp - rfa.prev_timestamp) / 1e3;
    }
    return static_cast<Float64>(rfa.curr_timestamp - timestamps.back()) / 1e3;
}

Float64 rollupScrapeInterval(RollupFuncArg & rfa)
{
    /// Calculate the average interval between data points.
    auto timestamps = rfa.timestamps;
    if (isNaN(rfa.prev_value))
    {
        if (timestamps.size() < 2)
            return nan;
        return (static_cast<Float64>(timestamps.back() - timestamps[0]) / 1e3) / static_cast<Float64>(timestamps.size() - 1);
    }
    if (timestamps.empty())
        return nan;
    return (static_cast<Float64>(timestamps.back() - rfa.prev_timestamp) / 1e3) / static_cast<Float64>(timestamps.size());
}

Float64 rollupChangesPrometheus(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    /// Do not take into account rfa.prevValue like Prometheus does.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/1962
    if (values.empty())
        return nan;
    Float64 prev_value = values[0];
    Int64 n = 0;
    for (Float64 v : values.subspan(1))
    {
        if (v != prev_value)
        {
            if (GoCompat::abs(v - prev_value) < 1e-12 * GoCompat::abs(v))
            {
                /// This may be precision error. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/767#issuecomment-1650932203
                continue;
            }
            ++n;
            prev_value = v;
        }
    }
    return static_cast<Float64>(n);
}

Float64 rollupChanges(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    Float64 prev_value = rfa.prev_value;
    Int64 n = 0;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        /// Assume that the value didn't change during the current gap if realPrevValue exists.
        if (!isNaN(rfa.real_prev_value))
        {
            prev_value = rfa.real_prev_value;
        }
        else
        {
            ++n;
            prev_value = values[0];
            values = values.subspan(1);
        }
    }
    for (Float64 v : values)
    {
        if (v != prev_value)
        {
            if (GoCompat::abs(v - prev_value) < 1e-12 * GoCompat::abs(v))
            {
                /// This may be precision error. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/767#issuecomment-1650932203
                continue;
            }
            ++n;
            prev_value = v;
        }
    }
    return static_cast<Float64>(n);
}

Float64 rollupIncreases(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
    {
        if (isNaN(rfa.prev_value))
            return nan;
        return 0;
    }
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        prev_value = values[0];
        values = values.subspan(1);
    }
    if (values.empty())
        return 0;
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v > prev_value)
        {
            if (GoCompat::abs(v - prev_value) < 1e-12 * GoCompat::abs(v))
            {
                /// This may be precision error. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/767#issuecomment-1650932203
                continue;
            }
            ++n;
        }
        prev_value = v;
    }
    return static_cast<Float64>(n);
}

Float64 rollupResets(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
    {
        if (isNaN(rfa.prev_value))
            return nan;
        return 0;
    }
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        prev_value = values[0];
        values = values.subspan(1);
    }
    if (values.empty())
        return 0;
    Int64 n = 0;
    for (Float64 v : values)
    {
        if (v < prev_value)
        {
            if (GoCompat::abs(v - prev_value) < 1e-12 * GoCompat::abs(v))
            {
                /// This may be precision error. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/767#issuecomment-1650932203
                continue;
            }
            ++n;
        }
        prev_value = v;
    }
    return static_cast<Float64>(n);
}

Float64 rollupOpen(RollupFuncArg & rfa)
{
    Float64 v = getFirstValueForCandlestick(rfa);
    if (!isNaN(v))
        return v;
    auto values = getCandlestickValues(rfa);
    if (values.empty())
        return nan;
    return values[0];
}

Float64 rollupClose(RollupFuncArg & rfa)
{
    auto values = getCandlestickValues(rfa);
    if (values.empty())
        return getFirstValueForCandlestick(rfa);
    return values.back();
}

Float64 rollupHigh(RollupFuncArg & rfa)
{
    auto values = getCandlestickValues(rfa);
    Float64 max_v = getFirstValueForCandlestick(rfa);
    if (isNaN(max_v))
    {
        if (values.empty())
            return nan;
        max_v = values[0];
        values = values.subspan(1);
    }
    for (Float64 v : values)
    {
        if (v > max_v)
            max_v = v;
    }
    return max_v;
}

Float64 rollupLow(RollupFuncArg & rfa)
{
    auto values = getCandlestickValues(rfa);
    Float64 min_v = getFirstValueForCandlestick(rfa);
    if (isNaN(min_v))
    {
        if (values.empty())
            return nan;
        min_v = values[0];
        values = values.subspan(1);
    }
    for (Float64 v : values)
    {
        if (v < min_v)
            min_v = v;
    }
    return min_v;
}

Float64 rollupModeOverTime(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    /// Copy rfa.values, since modeNoNaNs modifies its argument.
    std::vector<Float64> a(rfa.values.begin(), rfa.values.end());
    return modeNoNaNs(rfa.prev_value, a);
}

Float64 rollupAscentOverTime(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        prev_value = values[0];
        values = values.subspan(1);
    }
    Float64 s = 0;
    for (Float64 v : values)
    {
        Float64 d = v - prev_value;
        if (d > 0)
            s += d;
        prev_value = v;
    }
    return s;
}

Float64 rollupDescentOverTime(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    Float64 prev_value = rfa.prev_value;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        prev_value = values[0];
        values = values.subspan(1);
    }
    Float64 s = 0;
    for (Float64 v : values)
    {
        Float64 d = prev_value - v;
        if (d > 0)
            s += d;
        prev_value = v;
    }
    return s;
}

Float64 rollupZScoreOverTime(RollupFuncArg & rfa)
{
    /// See https://about.gitlab.com/blog/2019/07/23/anomaly-detection-using-prometheus/#using-z-score-for-anomaly-detection
    Float64 scrape_interval = rollupScrapeInterval(rfa);
    Float64 lag = rollupLag(rfa);
    if (isNaN(scrape_interval) || isNaN(lag) || lag > scrape_interval)
        return nan;
    Float64 d = rollupLast(rfa) - rollupAvg(rfa);
    if (d == 0)
        return 0;
    return d / rollupStddev(rfa);
}

Float64 rollupFirst(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    return values[0];
}

Float64 rollupDistinct(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    if (values.empty())
        return nan;
    /// Go counts the keys of `map[float64]struct{}`: equal values (+0 and -0 too) share a key, every NaN is a new key.
    std::unordered_set<UInt64> m;
    size_t nans = 0;
    for (Float64 v : values)
    {
        if (isNaN(v))
            ++nans;
        else
            m.insert(std::bit_cast<UInt64>(v == 0 ? 0.0 : v));
    }
    return static_cast<Float64>(m.size() + nans);
}

Float64 rollupIntegrate(RollupFuncArg & rfa)
{
    /// There is no need in handling NaNs here, since they must be cleaned up before calling rollup funcs.
    auto values = rfa.values;
    auto timestamps = rfa.timestamps;
    Float64 prev_value = rfa.prev_value;
    Int64 prev_timestamp = rfa.curr_timestamp - rfa.window;
    if (isNaN(prev_value))
    {
        if (values.empty())
            return nan;
        prev_value = values[0];
        prev_timestamp = timestamps[0];
        values = values.subspan(1);
        timestamps = timestamps.subspan(1);
    }

    Float64 sum = 0;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Int64 timestamp = timestamps[i];
        Float64 dt = static_cast<Float64>(timestamp - prev_timestamp) / 1e3;
        sum += prev_value * dt;
        prev_timestamp = timestamp;
        prev_value = values[i];
    }
    /// Only extrapolate the last value through to currTimestamp when the time series has any sample after
    /// the lookbehind window. When realNextValue is NaN the series has effectively ended at prevTimestamp,
    /// so accruing area past it would overcount the integral.
    /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/9474
    if (!isNaN(rfa.real_next_value))
    {
        Float64 dt = static_cast<Float64>(rfa.curr_timestamp - prev_timestamp) / 1e3;
        sum += prev_value * dt;
    }
    return sum;
}

}

}
