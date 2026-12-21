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


/// ---- The `Histogram` of `github.com/VictoriaMetrics/metrics`, as `histogram_over_time` uses it ----


/// ---- Factories ----

NewRollupFunc newRollupFuncOneArg(RollupFunc rf)
{
    return [rf](const std::vector<RollupArg> & args, const EvalConfig &)
    {
        expectRollupArgsNum(args, 1);
        return rf;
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
        {"default_rollup", newRollupFuncOneArg(rollupDefault)},
        /// `timestamp` function must return timestamp for the last datapoint on the current window
        /// in order to properly handle offset and timestamps unaligned to the current step.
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


}

}
