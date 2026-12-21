/// Ported from VictoriaMetrics `app/vmselect/promql/eval.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes (#11862).
///
/// Not ported: query tracing, the memory limits (`-search.maxMemoryPerQuery` and the limit by `memory.Allowed()`),
/// multi-tenancy, partial responses and the rollup result cache. The cache is not ported, but its effects on the results
/// of a request served from an empty cache are reproduced (see `evalRollupFuncWithMetricExpr` and `evalInstantRollup`).
/// VictoriaMetrics evaluates series and arguments on parallel workers; here they are evaluated sequentially, in order,
/// so the results don't depend on scheduling.

#include <Storages/TimeSeries/MetricsQL/Eval.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Parsers/MetricsQL/Optimizer.h>
#include <Parsers/MetricsQL/Utils.h>
#include <Storages/TimeSeries/MetricsQL/AggrIncremental.h>
#include <Storages/TimeSeries/MetricsQL/BinaryOp.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>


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

/// The minimum number of points per timeseries for enabling time rounding (`minTimeseriesPointsForTimeRounding`).
constexpr Int64 min_timeseries_points_for_time_rounding = 50;

/// `-search.minWindowForInstantRollupOptimization` (default 3h) and `-search.cacheTimestampOffset` (default 5m).
constexpr Int64 min_window_for_instant_rollup_optimization = 3 * 3600 * 1000;
constexpr Int64 cache_timestamp_offset = 5 * 60 * 1000;

template <typename T>
const T * as(const ExprPtr & e)
{
    return dynamic_cast<const T *>(e.get());
}

String exprString(const Expr & e)
{
    String res;
    e.appendString(res);
    return res;
}

Int64 durationOrZero(const std::shared_ptr<DurationExpr> & de, Int64 step)
{
    return de ? de->duration(step) : 0;
}

/// `DurationExpr.NonNegativeDuration` with the message of its callers.
Int64 nonNegativeDuration(const std::shared_ptr<DurationExpr> & de, Int64 step, std::string_view what, const Expr & expr)
{
    Int64 d = durationOrZero(de, step);
    if (d < 0)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "cannot parse {} in square brackets at {}: unexpected negative duration {}ms",
            what,
            exprString(expr),
            d);
    return d;
}

/// `ValidateMaxPointsPerSeries`, with the prefix and suffix its callers add to the error.
void checkMaxPointsPerSeries(
    Int64 start, Int64 end, Int64 step, Int64 max_points, int error_code, std::string_view prefix, std::string_view suffix)
{
    if (step == 0)
        throw Exception(error_code, "{}step can't be equal to zero{}", prefix, suffix);
    Int64 points = (end - start) / step + 1;
    if (points > max_points)
        throw Exception(
            error_code,
            "{}too many points for the given start={}, end={} and step={}: {}; the maximum number of points is {}{}",
            prefix, start, end, step, points, max_points, suffix);
}

const EvalSettings & settingsOf(const EvalConfig & ec)
{
    if (!ec.settings)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: EvalConfig has no settings");
    return *ec.settings;
}

TimeseriesList evalExprInternal(const EvalConfig & ec, const ExprPtr & e);

TimeseriesList evalRollupFunc(
    const EvalConfig & ec, std::string_view func_name, const RollupFunc & rf, const ExprPtr & expr, const RollupExpr & re,
    IncrementalAggrFuncContext * iafc);


/// ---- argument evaluation ----

std::vector<TimeseriesList> evalExprsSequentially(const EvalConfig & ec, const std::vector<ExprPtr> & es)
{
    std::vector<TimeseriesList> rvs;
    rvs.reserve(es.size());
    for (const auto & e : es)
        rvs.push_back(evalExpr(ec, e));
    return rvs;
}

/// `evalExprsInParallel`: the args are evaluated in order; the first error in arg order wins, as in Go.
std::vector<TimeseriesList> evalExprsInParallel(const EvalConfig & ec, const std::vector<ExprPtr> & es)
{
    return evalExprsSequentially(ec, es);
}

std::shared_ptr<FuncExpr> makeDefaultRollupFuncExpr(const ExprPtr & arg)
{
    auto fe = std::make_shared<FuncExpr>();
    fe->name = "default_rollup";
    fe->args = {arg};
    return fe;
}

std::shared_ptr<RollupExpr> getRollupExprArg(const ExprPtr & arg)
{
    auto re = std::dynamic_pointer_cast<RollupExpr>(arg);
    if (!re)
    {
        /// Wrap non-rollup arg into RollupExpr.
        auto res = std::make_shared<RollupExpr>();
        res->expr = arg;
        return res;
    }
    if (!re->forSubquery())
    {
        /// Return standard rollup if it doesn't contain subquery.
        return re;
    }
    if (!as<MetricExpr>(re->expr))
    {
        /// arg contains subquery.
        return re;
    }
    /// Convert me[w:step] -> default_rollup(me)[w:step]
    auto re_new = std::make_shared<RollupExpr>(*re);
    auto inner = std::make_shared<RollupExpr>();
    inner->expr = re->expr;
    re_new->expr = makeDefaultRollupFuncExpr(inner);
    return re_new;
}

std::pair<std::vector<RollupArg>, std::shared_ptr<RollupExpr>> evalRollupFuncArgs(const EvalConfig & ec, const FuncExpr & fe)
{
    std::shared_ptr<RollupExpr> re;
    int rollup_arg_idx = getRollupArgIdx(fe);
    if (static_cast<Int64>(fe.args.size()) <= rollup_arg_idx)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "expecting at least {} args to {}; got {} args; expr: {}",
            rollup_arg_idx + 1,
            GoCompat::quote(fe.name),
            fe.args.size(),
            GoCompat::quote(exprString(fe)));
    std::vector<RollupArg> args;
    args.reserve(fe.args.size());
    for (size_t i = 0; i < fe.args.size(); ++i)
    {
        if (static_cast<Int64>(i) == rollup_arg_idx)
        {
            re = getRollupExprArg(fe.args[i]);
            args.emplace_back(re);
            continue;
        }
        args.emplace_back(evalExpr(ec, fe.args[i]));
    }
    return {std::move(args), std::move(re)};
}

bool getKeepMetricNames(const ExprPtr & expr_)
{
    ExprPtr expr = expr_;
    if (const auto * ae = as<AggrFuncExpr>(expr))
    {
        /// Extract rollupFunc(...) from aggrFunc(rollupFunc(...)).
        /// This case is possible when optimized aggrFunc calculations are used such as `sum(rate(...))`.
        if (ae->args.size() != 1)
            return false;
        expr = ae->args[0];
    }
    if (const auto * fe = as<FuncExpr>(expr))
        return fe->keep_metric_names;
    return false;
}


/// ---- series helpers ----

void removeNanValues(
    std::vector<Float64> & dst_values, std::vector<Int64> & dst_timestamps, std::span<const Float64> values, std::span<const Int64> timestamps)
{
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (std::isnan(values[i]))
            continue;
        dst_values.push_back(values[i]);
        dst_timestamps.push_back(timestamps[i]);
    }
}

void dropStaleNaNs(std::string_view func_name, std::vector<Float64> & values, std::vector<Int64> & timestamps, const EvalSettings & settings)
{
    if (settings.no_stale_markers || func_name == "default_rollup" || func_name == "stale_samples_over_time")
    {
        /// Do not drop Prometheus staleness marks (aka stale NaNs) for default_rollup() function,
        /// since it uses them for Prometheus-style staleness detection.
        /// Do not drop staleness marks for stale_samples_over_time() function, since it needs
        /// to calculate the number of staleness markers.
        return;
    }
    size_t j = 0;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (Decimal::isStaleNaN(values[i]))
            continue;
        values[j] = values[i];
        timestamps[j] = timestamps[i];
        ++j;
    }
    values.resize(j);
    timestamps.resize(j);
}

UInt64 doRollupForTimeseries(
    std::string_view func_name,
    bool keep_metric_names,
    const RollupConfig & rc,
    Timeseries & ts_dst,
    const MetricName & mn_src,
    std::span<const Float64> values_src,
    std::span<const Int64> timestamps_src,
    const TimestampsPtr & shared_timestamps)
{
    ts_dst.metric_name = mn_src;
    if (!rc.tag_value.empty())
        ts_dst.metric_name.addTag("rollup", rc.tag_value);
    if (!keep_metric_names && !rollupFuncKeepsMetricName(func_name))
        ts_dst.metric_name.resetMetricGroup();
    ts_dst.values.clear();
    UInt64 samples_scanned = rc.doRollup(ts_dst.values, values_src, timestamps_src);
    ts_dst.timestamps = shared_timestamps;
    return samples_scanned;
}

/// `hasDuplicateSeries`. Sorts the tags of the series it checks, as the Go code does.
bool hasDuplicateSeries(TimeseriesList & tss)
{
    if (tss.size() <= 1)
        return false;
    std::unordered_set<String> m;
    for (auto & ts : tss)
    {
        if (!m.insert(marshalMetricNameSorted(ts->metric_name)).second)
            return true;
    }
    return false;
}

/// The effect of `rollupResultCache.PutSeries` on its argument: it sorts the tags of the series by key while checking them
/// for duplicates (if there are at least two series), and stops at the first duplicate.
void sortTagsAsPutSeries(TimeseriesList & tss)
{
    if (tss.size() <= 1)
        return;
    std::unordered_set<String> m;
    for (auto & ts : tss)
    {
        if (!m.insert(marshalMetricNameSorted(ts->metric_name)).second)
            return;
    }
}

/// `JoinTagFilterss`
std::vector<std::vector<LabelFilter>> joinTagFilterss(
    const std::vector<std::vector<LabelFilter>> & src, const std::vector<std::vector<LabelFilter>> & etfs)
{
    if (src.empty())
        return etfs;
    if (etfs.empty())
        return src;
    std::vector<std::vector<LabelFilter>> dst;
    for (const auto & tf : src)
    {
        for (const auto & etf : etfs)
        {
            auto tfs = tf;
            tfs.insert(tfs.end(), etf.begin(), etf.end());
            dst.push_back(std::move(tfs));
        }
    }
    return dst;
}


/// ---- window functions over selectors ----

TimeseriesList evalRollupWithIncrementalAggregate(
    const EvalConfig & ec,
    std::string_view func_name,
    bool keep_metric_names,
    IncrementalAggrFuncContext & iafc,
    std::vector<FetchedSeries> & rss,
    const RollupConfigs & configs,
    const TimestampsPtr & shared_timestamps)
{
    const auto & settings = settingsOf(ec);
    for (auto & rs : rss)
    {
        if (ec.check_cancelled)
            ec.check_cancelled();
        dropStaleNaNs(func_name, rs.values, rs.timestamps, settings);
        configs.pre_func(rs.values, rs.timestamps);
        for (const auto & rc : configs.rcs)
        {
            if (auto tsm = newTimeseriesMap(func_name, keep_metric_names, shared_timestamps, rs.metric_name))
            {
                rc->doTimeseriesMap(*tsm, rs.values, rs.timestamps);
                TimeseriesList tss;
                tsm->appendTimeseriesTo(tss);
                for (auto & ts : tss)
                    iafc.updateTimeseries(*ts);
                continue;
            }
            Timeseries ts;
            doRollupForTimeseries(func_name, keep_metric_names, *rc, ts, rs.metric_name, rs.values, rs.timestamps, shared_timestamps);
            iafc.updateTimeseries(ts);
        }
    }
    return iafc.finalizeTimeseries(settings.exp_with_fma);
}

TimeseriesList evalRollupNoIncrementalAggregate(
    const EvalConfig & ec,
    std::string_view func_name,
    bool keep_metric_names,
    std::vector<FetchedSeries> & rss,
    const RollupConfigs & configs,
    const TimestampsPtr & shared_timestamps)
{
    const auto & settings = settingsOf(ec);
    TimeseriesList tss;
    tss.reserve(rss.size() * configs.rcs.size());
    for (auto & rs : rss)
    {
        if (ec.check_cancelled)
            ec.check_cancelled();
        dropStaleNaNs(func_name, rs.values, rs.timestamps, settings);
        configs.pre_func(rs.values, rs.timestamps);
        for (const auto & rc : configs.rcs)
        {
            if (auto tsm = newTimeseriesMap(func_name, keep_metric_names, shared_timestamps, rs.metric_name))
            {
                rc->doTimeseriesMap(*tsm, rs.values, rs.timestamps);
                tsm->appendTimeseriesTo(tss);
                continue;
            }
            auto ts = std::make_shared<Timeseries>();
            doRollupForTimeseries(func_name, keep_metric_names, *rc, *ts, rs.metric_name, rs.values, rs.timestamps, shared_timestamps);
            tss.push_back(std::move(ts));
        }
    }
    return tss;
}

/// `evalRollupFuncNoCache`. `points_per_series` is used only by the memory limits, which are not ported.
TimeseriesList evalRollupFuncNoCache(
    const EvalConfig & ec,
    std::string_view func_name,
    const RollupFunc & rf,
    const ExprPtr & expr,
    const MetricExpr & me,
    IncrementalAggrFuncContext * iafc,
    Int64 window)
{
    if (window < 0)
        return {};
    const auto & settings = settingsOf(ec);

    /// Obtain rollup configs before fetching data from db, so type errors could be caught earlier.
    auto shared_timestamps = getTimestamps(ec.start, ec.end, ec.step, ec.max_points_per_series);
    auto configs = getRollupConfigs(
        func_name, rf, *expr, ec.start, ec.end, ec.step, ec.max_points_per_series, window, ec.lookback_delta, shared_timestamps, ec);

    /// Fetch the result.
    SearchQuery sq;
    sq.label_filterss = joinTagFilterss(me.label_filterss, ec.enforced_tag_filterss);
    Int64 min_timestamp = ec.start;
    if (needSilenceIntervalForRollupFunc(func_name))
        min_timestamp -= maxSilenceInterval(settings);
    if (window > ec.step)
        min_timestamp -= window;
    else
        min_timestamp -= ec.step;
    sq.min_timestamp = min_timestamp;
    sq.max_timestamp = ec.end;
    sq.max_series = ec.max_series;

    if (!ec.fetcher)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: EvalConfig has no series fetcher");
    auto rss = ec.fetcher->fetch(sq);
    if (rss.empty())
        return {};
    if (ec.query_stats)
        ec.query_stats->addSeriesFetched(static_cast<Int64>(rss.size()));

    /// Evaluate rollup.
    bool keep_metric_names = getKeepMetricNames(expr);
    if (iafc)
        return evalRollupWithIncrementalAggregate(ec, func_name, keep_metric_names, *iafc, rss, configs, shared_timestamps);
    return evalRollupNoIncrementalAggregate(ec, func_name, keep_metric_names, rss, configs, shared_timestamps);
}

/// `getMinMaxInstantValues`; the series come in the order they were first seen (Go iterates a map here).
std::pair<TimeseriesList, bool> getMinMaxInstantValues(
    TimeseriesList & tss_cached, TimeseriesList & tss_start, TimeseriesList & tss_end, Int64 timestamp, Float64 (*f)(Float64, Float64))
{
    std::unordered_map<String, size_t> m;
    TimeseriesList rvs;
    for (auto & ts : tss_cached)
    {
        auto [_, inserted] = m.emplace(marshalMetricNameSorted(ts->metric_name), rvs.size());
        if (!inserted)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: duplicate series found: {}", ts->metric_name.toString());
        rvs.push_back(ts);
    }

    std::unordered_map<String, TimeseriesPtr> m_start;
    for (auto & ts : tss_start)
    {
        String key = marshalMetricNameSorted(ts->metric_name);
        if (!m_start.emplace(key, ts).second)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: duplicate series found: {}", ts->metric_name.toString());
        auto it = m.find(key);
        if (it != m.end() && !std::isnan(rvs[it->second]->values[0]))
        {
            auto & ts_cached = rvs[it->second];
            if (!std::isnan(ts->values[0]))
                ts_cached->values[0] = f(ts->values[0], ts_cached->values[0]);
        }
        else if (it != m.end())
        {
            rvs[it->second] = ts;
        }
        else
        {
            m.emplace(key, rvs.size());
            rvs.push_back(ts);
        }
    }

    for (auto & ts : tss_end)
    {
        String key = marshalMetricNameSorted(ts->metric_name);
        auto it = m.find(key);
        if (it == m.end())
            continue;
        const auto & ts_cached = rvs[it->second];
        if (!std::isnan(ts_cached->values[0]) && !std::isnan(ts->values[0]))
        {
            if (ts->values[0] == f(ts->values[0], ts_cached->values[0]))
            {
                auto it_start = m_start.find(key);
                if (it_start == m_start.end() || std::isnan(it_start->second->values[0])
                    || it_start->second->values[0] != f(ts->values[0], it_start->second->values[0]))
                    return {{}, false};
            }
        }
    }

    /// `setInstantTimestamp`
    auto timestamps = std::make_shared<Timestamps>(1, timestamp);
    for (auto & ts : rvs)
        ts->timestamps = timestamps;
    return {std::move(rvs), true};
}

/// `getSumInstantValues`: tssCached + tssStart - tssEnd.
TimeseriesList getSumInstantValues(TimeseriesList & tss_cached, TimeseriesList & tss_start, TimeseriesList & tss_end, Int64 timestamp)
{
    std::unordered_map<String, size_t> m;
    TimeseriesList rvs;
    for (auto & ts : tss_cached)
    {
        auto [_, inserted] = m.emplace(marshalMetricNameSorted(ts->metric_name), rvs.size());
        if (!inserted)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: duplicate series found: {}", ts->metric_name.toString());
        rvs.push_back(ts);
    }

    for (auto & ts : tss_start)
    {
        String key = marshalMetricNameSorted(ts->metric_name);
        auto it = m.find(key);
        if (it != m.end() && !std::isnan(rvs[it->second]->values[0]))
        {
            if (!std::isnan(ts->values[0]))
                rvs[it->second]->values[0] += ts->values[0];
        }
        else if (it != m.end())
        {
            rvs[it->second] = ts;
        }
        else
        {
            m.emplace(key, rvs.size());
            rvs.push_back(ts);
        }
    }

    for (auto & ts : tss_end)
    {
        String key = marshalMetricNameSorted(ts->metric_name);
        auto it = m.find(key);
        if (it != m.end() && !std::isnan(rvs[it->second]->values[0]))
        {
            if (!std::isnan(ts->values[0]))
                rvs[it->second]->values[0] -= ts->values[0];
        }
    }

    auto timestamps = std::make_shared<Timestamps>(1, timestamp);
    for (auto & ts : rvs)
        ts->timestamps = timestamps;
    return rvs;
}

std::shared_ptr<RollupExpr> copyRollupExprWithoutOffset(const ExprPtr & e)
{
    const auto * re = as<RollupExpr>(e);
    if (!re)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: expecting a window expression, got {}", exprString(*e));
    auto res = std::make_shared<RollupExpr>(*re);
    res->offset = nullptr;
    return res;
}

/// `evalInstantRollup`, for `ec.start == ec.end`.
///
/// VictoriaMetrics reads instant values from its rollup result cache when the request may be cached and the window is at
/// least `-search.minWindowForInstantRollupOptimization` (3h). The cache isn't ported: this reproduces the request
/// VictoriaMetrics serves from an empty cache, which evaluates the window at `now - -search.cacheTimestampOffset` (5m)
/// and corrects it for a later `time`, and rewrites `avg_over_time` and `rate` into other window functions.
/// A request served from a filled cache (repeated requests) can give different values in VictoriaMetrics.
TimeseriesList evalInstantRollup(
    const EvalConfig & ec,
    std::string_view func_name,
    const RollupFunc & rf,
    const ExprPtr & expr,
    const MetricExpr & me,
    IncrementalAggrFuncContext * iafc,
    Int64 window)
{
    if (ec.start != ec.end)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: evalInstantRollup cannot be called on non-empty time range");
    const Int64 timestamp = ec.start;

    auto eval_at = [&](Int64 at, Int64 at_window)
    {
        auto ec_copy = ec.copy();
        ec_copy->start = at;
        ec_copy->end = at;
        return evalRollupFuncNoCache(*ec_copy, func_name, rf, expr, me, iafc, at_window);
    };
    auto too_big_offset = [&](Int64 offset)
    {
        Int64 max_offset = std::min(window / 2, Int64{1800 * 1000});
        return offset >= max_offset;
    };
    /// `getCachedSeries` with an empty cache.
    auto get_cached_series = [&]() -> std::pair<TimeseriesList, Int64>
    {
        Int64 now = static_cast<Int64>(std::chrono::duration_cast<std::chrono::seconds>(
                                           std::chrono::system_clock::now().time_since_epoch()).count());
        Int64 start = now * 1000 - cache_timestamp_offset;
        Int64 offset = timestamp - start;
        if (offset < 0)
        {
            start = timestamp;
            offset = 0;
        }
        if (too_big_offset(offset))
            return {eval_at(timestamp, window), 0};
        auto tss = eval_at(start, window);
        if (hasDuplicateSeries(tss))
            return {eval_at(timestamp, window), 0};
        return {std::move(tss), offset};
    };
    const auto * iafc_ae = iafc ? as<AggrFuncExpr>(expr) : nullptr;
    auto iafc_name_is = [&](std::string_view name) { return iafc_ae && GoCompat::equalFold(iafc_ae->name, name); };

    if (!ec.mayCache())
        return eval_at(timestamp, window);
    if (window < min_window_for_instant_rollup_optimization)
        return eval_at(timestamp, window);

    if (func_name == "avg_over_time")
    {
        if (iafc)
            return eval_at(timestamp, window);
        /// Optimized calculation for instant rollup avg_over_time(m[d]) as (sum_over_time(m[d]) / count_over_time(m[d])).
        const auto * fe = as<FuncExpr>(expr);
        auto new_arg = copyRollupExprWithoutOffset(fe->args[0]);
        auto be = std::make_shared<BinaryOpExpr>();
        be->op = "/";
        be->keep_metric_names = fe->keep_metric_names;
        auto left = std::make_shared<FuncExpr>();
        left->name = "sum_over_time";
        left->args = {new_arg};
        left->keep_metric_names = fe->keep_metric_names;
        auto right = std::make_shared<FuncExpr>();
        right->name = "count_over_time";
        right->args = {new_arg};
        right->keep_metric_names = fe->keep_metric_names;
        be->left = left;
        be->right = right;
        return evalExpr(ec, be);
    }
    if (func_name == "rate")
    {
        /// Optimized calculation for instant rollup rate(m[d]) as (increase(m[d]) / d).
        if (iafc)
        {
            if (!iafc_name_is("sum"))
                return eval_at(timestamp, window);
            const auto * afe = as<AggrFuncExpr>(expr);
            const auto * fe = as<FuncExpr>(afe->args[0]);
            auto fe_increase = std::make_shared<FuncExpr>(*fe);
            fe_increase->name = "increase";
            auto new_arg = copyRollupExprWithoutOffset(fe->args[0]);
            fe_increase->args = {new_arg};
            Int64 d = durationOrZero(new_arg->window, ec.step);
            if (d == 0)
                d = ec.step;
            auto afe_increase = std::make_shared<AggrFuncExpr>(*afe);
            afe_increase->args = {fe_increase};
            auto be = std::make_shared<BinaryOpExpr>();
            be->op = "/";
            be->keep_metric_names = true;
            be->left = afe_increase;
            auto n = std::make_shared<NumberExpr>();
            n->n = static_cast<Float64>(d) / 1000;
            be->right = n;
            return evalExpr(ec, be);
        }
        const auto * fe = as<FuncExpr>(expr);
        auto fe_increase = std::make_shared<FuncExpr>(*fe);
        fe_increase->name = "increase";
        auto new_arg = copyRollupExprWithoutOffset(fe->args[0]);
        fe_increase->args = {new_arg};
        Int64 d = durationOrZero(new_arg->window, ec.step);
        if (d == 0)
            d = ec.step;
        auto be = std::make_shared<BinaryOpExpr>();
        be->op = "/";
        be->keep_metric_names = fe->keep_metric_names;
        be->left = fe_increase;
        auto n = std::make_shared<NumberExpr>();
        n->n = static_cast<Float64>(d) / 1000;
        be->right = n;
        return evalExpr(ec, be);
    }
    if (func_name == "max_over_time" || func_name == "min_over_time")
    {
        const bool is_max = func_name == "max_over_time";
        if (iafc && !iafc_name_is(is_max ? "max" : "min"))
            return eval_at(timestamp, window);
        auto [tss_cached, offset] = get_cached_series();
        if (offset == 0)
            return tss_cached;
        auto tss_start = eval_at(timestamp, offset);
        if (hasDuplicateSeries(tss_start))
            return eval_at(timestamp, window);
        auto tss_end = eval_at(timestamp - window, offset);
        if (hasDuplicateSeries(tss_end))
            return eval_at(timestamp, window);
        auto f_max = [](Float64 a, Float64 b) { return a > b ? a : b; };
        auto f_min = [](Float64 a, Float64 b) { return a < b ? a : b; };
        auto [tss, ok] = getMinMaxInstantValues(
            tss_cached, tss_start, tss_end, timestamp, is_max ? static_cast<Float64 (*)(Float64, Float64)>(f_max) : f_min);
        if (!ok)
            return eval_at(timestamp, window);
        return tss;
    }
    if (func_name == "count_eq_over_time" || func_name == "count_gt_over_time" || func_name == "count_le_over_time"
        || func_name == "count_ne_over_time" || func_name == "count_over_time" || func_name == "increase"
        || func_name == "increase_pure" || func_name == "sum_over_time")
    {
        if (iafc && !iafc_name_is("sum"))
            return eval_at(timestamp, window);
        /// rf(m[window] @ timestamp) as rf(m[window] @ (timestamp-offset)) + rf(m[offset] @ timestamp) - rf(m[offset] @ (timestamp-window))
        auto [tss_cached, offset] = get_cached_series();
        if (offset == 0)
            return tss_cached;
        auto tss_start = eval_at(timestamp, offset);
        if (hasDuplicateSeries(tss_start))
            return eval_at(timestamp, window);
        auto tss_end = eval_at(timestamp - window, offset);
        if (hasDuplicateSeries(tss_end))
            return eval_at(timestamp, window);
        return getSumInstantValues(tss_cached, tss_start, tss_end, timestamp);
    }
    return eval_at(timestamp, window);
}

TimeseriesList evalRollupFuncWithMetricExpr(
    const EvalConfig & ec,
    std::string_view func_name,
    const RollupFunc & rf,
    const ExprPtr & expr,
    const MetricExpr & me,
    IncrementalAggrFuncContext * iafc,
    const std::shared_ptr<DurationExpr> & window_expr)
{
    Int64 window = nonNegativeDuration(window_expr, ec.step, "lookbehind window", *expr);
    if (me.isEmpty())
        return evalNumber(ec, nan);

    if (ec.start == ec.end)
        return evalInstantRollup(ec, func_name, rf, expr, me, iafc, window);

    if (!ec.mayCache())
        return evalRollupFuncNoCache(ec, func_name, rf, expr, me, iafc, window);

    /// VictoriaMetrics looks the series up in its rollup result cache here. On a miss (the cache isn't ported) it evaluates
    /// the whole range, `mergeSeries` returns the result as is, and `PutSeries` sorts the tags while checking for duplicates.
    auto tss = evalRollupFuncNoCache(ec, func_name, rf, expr, me, iafc, window);
    sortTagsAsPutSeries(tss);
    return tss;
}

/// `aggregateAbsentOverTime`: collapses tss to a single time series with 1 and nan values.
TimeseriesList aggregateAbsentOverTime(const EvalConfig & ec, const Expr & expr, const TimeseriesList & tss)
{
    auto rvs = getAbsentTimeseries(ec, expr);
    if (tss.empty())
        return rvs;
    for (size_t i = 0; i < tss[0]->values.size(); ++i)
    {
        for (const auto & ts : tss)
        {
            if (std::isnan(ts->values[i]))
            {
                rvs[0]->values[i] = nan;
                break;
            }
        }
    }
    return rvs;
}

TimeseriesList evalRollupFuncWithSubquery(
    const EvalConfig & ec, std::string_view func_name, const RollupFunc & rf, const ExprPtr & expr, const RollupExpr & re)
{
    const auto & settings = settingsOf(ec);
    Int64 step = nonNegativeDuration(re.step, ec.step, "step", *expr);
    if (step == 0)
        step = ec.step;
    Int64 window = nonNegativeDuration(re.window, ec.step, "lookbehind window", *expr);

    auto ec_sq = ec.copy();
    ec_sq->start -= window + step + maxSilenceInterval(settings);
    ec_sq->end += step;
    ec_sq->step = step;
    ec_sq->max_points_per_series = settings.max_points_subquery_per_series;
    /// Unconditionally align start and end args to step for subquery as Prometheus does.
    std::tie(ec_sq->start, ec_sq->end) = alignStartEnd(ec_sq->start, ec_sq->end, ec_sq->step);
    checkMaxPointsPerSeries(
        ec_sq->start, ec_sq->end, ec_sq->step, ec_sq->max_points_per_series, ErrorCodes::TOO_MANY_ROWS, "",
        "; (see -search.maxPointsSubqueryPerTimeseries command-line flag)");

    auto tss_sq = evalExpr(*ec_sq, re.expr);
    if (tss_sq.empty())
        return {};
    auto shared_timestamps = getTimestamps(ec.start, ec.end, ec.step, ec.max_points_per_series);
    auto configs = getRollupConfigs(
        func_name, rf, *expr, ec.start, ec.end, ec.step, ec.max_points_per_series, window, ec.lookback_delta, shared_timestamps, ec);

    bool keep_metric_names = getKeepMetricNames(expr);
    TimeseriesList tss;
    tss.reserve(tss_sq.size() * configs.rcs.size());
    std::vector<Float64> values;
    std::vector<Int64> timestamps;
    for (const auto & ts_sq : tss_sq)
    {
        if (ec.check_cancelled)
            ec.check_cancelled();
        values.clear();
        timestamps.clear();
        removeNanValues(values, timestamps, ts_sq->values, ts_sq->getTimestamps());
        configs.pre_func(values, timestamps);
        for (const auto & rc : configs.rcs)
        {
            if (auto tsm = newTimeseriesMap(func_name, keep_metric_names, shared_timestamps, ts_sq->metric_name))
            {
                rc->doTimeseriesMap(*tsm, values, timestamps);
                tsm->appendTimeseriesTo(tss);
                continue;
            }
            auto ts = std::make_shared<Timeseries>();
            doRollupForTimeseries(func_name, keep_metric_names, *rc, *ts, ts_sq->metric_name, values, timestamps, shared_timestamps);
            tss.push_back(std::move(ts));
        }
    }
    return tss;
}

TimeseriesList evalRollupFuncWithoutAt(
    const EvalConfig & ec, std::string_view func_name_, const RollupFunc & rf, const ExprPtr & expr, const RollupExpr & re,
    IncrementalAggrFuncContext * iafc)
{
    String func_name = GoCompat::toLower(func_name_);
    std::shared_ptr<EvalConfig> ec_holder;
    const EvalConfig * ec_new = &ec;
    Int64 offset = 0;
    if (re.offset)
    {
        offset = re.offset->duration(ec.step);
        ec_holder = ec_new->copy();
        ec_holder->start -= offset;
        ec_holder->end -= offset;
        ec_new = ec_holder.get();
    }
    if (func_name == "rollup_candlestick")
    {
        /// Automatically apply `offset -step` to `rollup_candlestick` function in order to obtain expected OHLC results.
        Int64 step = ec_new->step;
        ec_holder = ec_new->copy();
        ec_holder->start += step;
        ec_holder->end += step;
        ec_new = ec_holder.get();
        offset -= step;
    }
    TimeseriesList rvs;
    if (const auto * me = as<MetricExpr>(re.expr))
    {
        rvs = evalRollupFuncWithMetricExpr(*ec_new, func_name, rf, expr, *me, iafc, re.window);
    }
    else
    {
        if (iafc)
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: iafc must be nil for rollup {} over subquery {}", func_name, exprString(re));
        rvs = evalRollupFuncWithSubquery(*ec_new, func_name, rf, expr, re);
    }
    if (func_name == "absent_over_time")
        rvs = aggregateAbsentOverTime(*ec_new, *re.expr, rvs);
    if (offset != 0 && !rvs.empty())
    {
        /// Make a copy of timestamps, since they may be used in other values.
        auto dst_timestamps = std::make_shared<Timestamps>(*rvs[0]->timestamps);
        for (auto & t : *dst_timestamps)
            t += offset;
        for (auto & ts : rvs)
            ts->timestamps = dst_timestamps;
    }
    return rvs;
}

/// expr may contain:
/// - rollupFunc(m) if iafc is nullptr
/// - aggrFunc(rollupFunc(m)) if iafc isn't nullptr
TimeseriesList evalRollupFunc(
    const EvalConfig & ec, std::string_view func_name, const RollupFunc & rf, const ExprPtr & expr, const RollupExpr & re,
    IncrementalAggrFuncContext * iafc)
{
    if (!re.at)
        return evalRollupFuncWithoutAt(ec, func_name, rf, expr, re, iafc);
    auto tss_at = evalExpr(ec, re.at);
    if (tss_at.size() != 1)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS, "`@` modifier must return a single series; it returns {} series instead", tss_at.size());
    Float64 at_value = nan;
    for (Float64 v : tss_at[0]->values)
    {
        if (!std::isnan(v))
        {
            at_value = v;
            break;
        }
    }
    if (std::isnan(at_value))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "`@` modifier must return a non-NaN value");
    Int64 at_timestamp = GoCompat::float64ToInt64(at_value * 1000);
    auto ec_new = ec.copy();
    ec_new->start = at_timestamp;
    ec_new->end = at_timestamp;
    auto tss = evalRollupFuncWithoutAt(*ec_new, func_name, rf, expr, re, iafc);

    /// Expand single-point tss to the original time range.
    auto timestamps = ec.getSharedTimestamps();
    for (auto & ts : tss)
    {
        Float64 v = ts->values.at(0);
        ts->values.assign(timestamps->size(), v);
        ts->timestamps = timestamps;
    }
    return tss;
}


/// ---- aggregate functions, transforms and binary operators ----

/// `tryGetArgRollupFuncWithMetricExpr`
std::pair<std::shared_ptr<FuncExpr>, const NewRollupFunc *> tryGetArgRollupFuncWithMetricExpr(const AggrFuncExpr & ae)
{
    if (ae.args.size() != 1)
        return {};
    const ExprPtr & e = ae.args[0];
    /// Make sure e contains one of the following:
    /// - metricExpr
    /// - metricExpr[d]
    /// - rollupFunc(metricExpr)
    /// - rollupFunc(metricExpr[d])
    if (const auto * me = as<MetricExpr>(e))
    {
        if (me->isEmpty())
            return {};
        auto fe = makeDefaultRollupFuncExpr(e);
        return {fe, getRollupFunc(fe->name)};
    }
    if (const auto * re = as<RollupExpr>(e))
    {
        const auto * me = as<MetricExpr>(re->expr);
        if (!me || me->isEmpty() || re->forSubquery())
            return {};
        auto fe = makeDefaultRollupFuncExpr(e);
        return {fe, getRollupFunc(fe->name)};
    }
    auto fe = std::dynamic_pointer_cast<FuncExpr>(e);
    if (!fe)
        return {};
    const auto * nrf = getRollupFunc(fe->name);
    if (!nrf)
        return {};
    int rollup_arg_idx = getRollupArgIdx(*fe);
    /// Go indexes `fe.Args[-1]` (and panics) for `quantiles_over_time()` without args; decline the optimization instead.
    if (rollup_arg_idx < 0 || rollup_arg_idx >= static_cast<Int64>(fe->args.size()))
        return {};
    const ExprPtr & arg = fe->args[rollup_arg_idx];
    if (const auto * me = as<MetricExpr>(arg))
    {
        if (me->isEmpty())
            return {};
        return {fe, nrf};
    }
    if (const auto * re = as<RollupExpr>(arg))
    {
        const auto * me = as<MetricExpr>(re->expr);
        if (!me || me->isEmpty() || re->forSubquery())
            return {};
        return {fe, nrf};
    }
    return {};
}

TimeseriesList evalTransformFunc(const EvalConfig & ec, const FuncExpr & fe)
{
    const auto * tf = getTransformFunc(fe.name);
    if (!tf)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unknown func {}", GoCompat::quote(fe.name));
    TransformFuncArg tfa;
    tfa.ec = &ec;
    tfa.fe = &fe;
    /// `union` args are evaluated in parallel in Go, the others sequentially; both give the same results.
    tfa.args = evalExprsSequentially(ec, fe.args);
    return (*tf)(tfa);
}

TimeseriesList evalAggrFunc(const EvalConfig & ec, const ExprPtr & e, const AggrFuncExpr & ae)
{
    if (const auto * callbacks = getIncrementalAggrFuncCallbacks(ae.name))
    {
        auto [fe, nrf] = tryGetArgRollupFuncWithMetricExpr(ae);
        if (fe)
        {
            /// There is an optimized path for calculating AggrFuncExpr over rollupFunc over MetricExpr.
            /// The optimized path saves RAM for aggregates over big number of time series.
            auto [args, re] = evalRollupFuncArgs(ec, *fe);
            auto rf = (*nrf)(args, ec);
            auto iafc = newIncrementalAggrFuncContext(ae, *callbacks);
            return evalRollupFunc(ec, fe->name, rf, e, *re, iafc.get());
        }
    }
    auto args = evalExprsInParallel(ec, ae.args);
    const auto * af = getAggrFunc(ae.name);
    if (!af)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unknown func {}", GoCompat::quote(ae.name));
    AggrFuncArg afa;
    afa.args = std::move(args);
    afa.ae = &ae;
    afa.ec = &ec;
    return (*af)(afa);
}

/// `binaryOpEvalOrder`: might change the order of evaluation of the left and right sides of a binary operation,
/// when there is chance to push down common label filters from exprFirst to exprSecond.
std::pair<ExprPtr, ExprPtr> binaryOpEvalOrder(const BinaryOpExpr & be)
{
    ExprPtr expr_first = be.left;
    ExprPtr expr_second = be.right;
    String op = GoCompat::toLower(be.op);
    if (op == "and" || op == "if")
    {
        /// For `and` and `if`, fetch the right-side series first, since it usually contains
        /// fewer time series and yields more specific filters for the left side.
        expr_first = be.right;
        expr_second = be.left;
    }
    if (be.fill_left && !be.fill_right)
    {
        /// For `fill_left(<value>)`, the unmatched series can only come from the right side, so evaluate it first.
        expr_first = be.right;
        expr_second = be.left;
    }
    return {expr_first, expr_second};
}

bool isAggrFuncWithoutGrouping(const ExprPtr & e)
{
    const auto * afe = as<AggrFuncExpr>(e);
    if (!afe)
        return false;
    return afe->modifier.args.empty();
}

/// `canPushdownCommonFilters`
bool canPushdownCommonFilters(const BinaryOpExpr & be)
{
    String op = GoCompat::toLower(be.op);
    if (op == "or" || op == "default")
        return false;
    if (isAggrFuncWithoutGrouping(be.left) || isAggrFuncWithoutGrouping(be.right))
        return false;
    /// Filters cannot be propagated when fill(<value>) modifier is used.
    if (be.fill_left && be.fill_right)
        return false;
    return true;
}

bool hasUnseededVolatileFunc(Expr & e)
{
    bool found = false;
    visitAll(e, [&](Expr & expr)
    {
        if (found)
            return;
        const auto * fe = expr.as<FuncExpr>();
        if (!fe)
            return;
        String name = GoCompat::toLower(fe->name);
        if (name == "now")
            found = true;
        else if (name == "rand" || name == "rand_normal" || name == "rand_exponential")
            found = fe->args.empty();
    });
    return found;
}

void visitOptimizedAggrs(const ExprPtr & e, const std::function<void(AggrFuncExpr & ae)> & f)
{
    visitAll(*e, [&](Expr & expr)
    {
        auto * ae = expr.as<AggrFuncExpr>();
        if (!ae)
            return;
        if (!getIncrementalAggrFuncCallbacks(ae->name))
            return;
        auto [fe, _] = tryGetArgRollupFuncWithMetricExpr(*ae);
        if (!fe)
            return;
        f(*ae);
    });
}

bool shouldOptimizeRepeatedBinaryOpSubexprs(const EvalConfig & ec, const ExprPtr & expr_first, const ExprPtr & expr_second)
{
    if (!ec.optimize_repeated_binary_op_subexprs)
        return false;
    if (ec.start == ec.end)
        return false;
    if (ec.no_cache)
        return false;

    std::unordered_set<String> candidates_first;
    visitOptimizedAggrs(expr_first, [&](AggrFuncExpr & ae)
    {
        if (hasUnseededVolatileFunc(ae))
            return;
        candidates_first.insert(exprString(ae));
    });
    if (candidates_first.empty())
        return false;

    bool repeated = false;
    visitOptimizedAggrs(expr_second, [&](AggrFuncExpr & ae)
    {
        if (repeated)
            return;
        repeated = candidates_first.contains(exprString(ae));
    });
    return repeated;
}

/// `regexp.QuoteMeta`
String quoteMeta(std::string_view s)
{
    String res;
    for (char c : s)
    {
        if (std::string_view("\\.+*?()|[]{}^$").find(c) != std::string_view::npos)
            res += '\\';
        res += c;
    }
    return res;
}

String joinRegexpValues(const std::vector<String> & a)
{
    String res;
    for (size_t i = 0; i < a.size(); ++i)
    {
        res += quoteMeta(a[i]);
        if (i + 1 < a.size())
            res += '|';
    }
    return res;
}

std::pair<TimeseriesList, TimeseriesList> execBinaryOpArgs(const EvalConfig & ec, const BinaryOpExpr & be)
{
    auto [expr_first, expr_second] = binaryOpEvalOrder(be);
    const bool first_is_left = expr_first == be.left;
    auto sort_result = [&](TimeseriesList tss_first, TimeseriesList tss_second) -> std::pair<TimeseriesList, TimeseriesList>
    {
        if (first_is_left)
            return {std::move(tss_first), std::move(tss_second)};
        return {std::move(tss_second), std::move(tss_first)};
    };
    if (canPushdownCommonFilters(be))
    {
        /// 1) execute the exprFirst
        /// 2) get common label filters for series returned at step 1
        /// 3) push down the found common label filters to exprSecond
        /// 4) execute the exprSecond with possible additional filters found at step 3
        auto tss_first = evalExpr(ec, expr_first);
        if (tss_first.empty() && !GoCompat::equalFold(be.op, "or"))
        {
            /// Fast path: there is no sense in executing the exprSecond when exprFirst returns an empty result.
            return {};
        }
        auto lfs = getCommonLabelFilters(tss_first, settingsOf(ec).max_binary_op_pushdown_label_values);
        lfs = trimFiltersByGroupModifier(lfs, be);
        expr_second = pushdownBinaryOpFilters(expr_second, lfs, settingsOf(ec).exp_with_fma);
        auto tss_second = evalExpr(ec, expr_second);
        return sort_result(std::move(tss_first), std::move(tss_second));
    }

    /// VictoriaMetrics executes the sides sequentially if there are cacheable repeated subexpressions in them,
    /// and in parallel otherwise. Both give the same series, but the sequential path returns them without
    /// restoring the left/right order changed by `binaryOpEvalOrder`, so this is reproduced.
    if (shouldOptimizeRepeatedBinaryOpSubexprs(ec, expr_first, expr_second))
    {
        auto tss_first = evalExpr(ec, expr_first);
        auto tss_second = evalExpr(ec, expr_second);
        return {std::move(tss_first), std::move(tss_second)};
    }

    auto tss_first = evalExpr(ec, expr_first);
    auto tss_second = evalExpr(ec, expr_second);
    return sort_result(std::move(tss_first), std::move(tss_second));
}

TimeseriesList evalBinaryOp(const EvalConfig & ec, const BinaryOpExpr & be)
{
    const auto * bf = getBinaryOpFunc(be.op, settingsOf(ec).exp_with_fma);
    if (!bf)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "unknown binary op {}", GoCompat::quote(be.op));
    auto [tss_left, tss_right] = execBinaryOpArgs(ec, be);
    BinaryOpFuncArg bfa;
    bfa.be = &be;
    bfa.left = std::move(tss_left);
    bfa.right = std::move(tss_right);
    return (*bf)(bfa);
}

TimeseriesList evalExprInternal(const EvalConfig & ec, const ExprPtr & e)
{
    if (ec.check_cancelled)
        ec.check_cancelled();
    if (as<MetricExpr>(e))
    {
        RollupExpr re;
        re.expr = e;
        return evalRollupFunc(ec, "default_rollup", rollupDefault, e, re, nullptr);
    }
    if (const auto * re = as<RollupExpr>(e))
        return evalRollupFunc(ec, "default_rollup", rollupDefault, e, *re, nullptr);
    if (const auto * fe = as<FuncExpr>(e))
    {
        const auto * nrf = getRollupFunc(fe->name);
        if (!nrf)
            return evalTransformFunc(ec, *fe);
        auto [args, re] = evalRollupFuncArgs(ec, *fe);
        auto rf = (*nrf)(args, ec);
        return evalRollupFunc(ec, fe->name, rf, e, *re, nullptr);
    }
    if (const auto * ae = as<AggrFuncExpr>(e))
        return evalAggrFunc(ec, e, *ae);
    if (const auto * be = as<BinaryOpExpr>(e))
        return evalBinaryOp(ec, *be);
    if (const auto * ne = as<NumberExpr>(e))
        return evalNumber(ec, ne->n);
    if (const auto * se = as<StringExpr>(e))
        return evalString(ec, se->s);
    if (const auto * de = as<DurationExpr>(e))
    {
        Int64 d = de->duration(ec.step);
        Float64 d_sec = static_cast<Float64>(d) / 1000;
        return evalNumber(ec, d_sec);
    }
    throw Exception(ErrorCodes::BAD_ARGUMENTS, "unexpected expression {}", GoCompat::quote(exprString(*e)));
}

}


void validateMaxPointsPerSeries(Int64 start, Int64 end, Int64 step, Int64 max_points)
{
    checkMaxPointsPerSeries(start, end, step, max_points, ErrorCodes::TOO_MANY_ROWS, "", "");
}

std::pair<Int64, Int64> alignStartEnd(Int64 start, Int64 end, Int64 step)
{
    /// Round start to the nearest smaller value divisible by step.
    start -= start % step;
    /// Round end to the nearest bigger value divisible by step.
    Int64 adjust = end % step;
    if (adjust > 0)
        end += step - adjust;
    return {start, end};
}

std::pair<Int64, Int64> adjustStartEnd(Int64 start, Int64 end, Int64 step, const EvalSettings & settings)
{
    if (settings.disable_cache)
    {
        /// Do not adjust start and end values when cache is disabled.
        return {start, end};
    }
    Int64 points = (end - start) / step + 1;
    if (points < min_timeseries_points_for_time_rounding)
    {
        /// Too small number of points for rounding.
        return {start, end};
    }

    /// Round start and end to values divisible by step in order to enable response caching (see EvalConfig::mayCache).
    std::tie(start, end) = alignStartEnd(start, end, step);

    /// Make sure that the new number of points is the same as the initial number of points.
    Int64 new_points = (end - start) / step + 1;
    while (new_points > points)
    {
        end -= step;
        --new_points;
    }
    return {start, end};
}

TimestampsPtr getTimestamps(Int64 start, Int64 end, Int64 step, Int64 max_points_per_series)
{
    if (step <= 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: Step must be bigger than 0; got {}", step);
    if (start > end)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: Start cannot exceed End; got {} vs {}", start, end);
    checkMaxPointsPerSeries(
        start, end, step, max_points_per_series, ErrorCodes::LOGICAL_ERROR, "BUG: ", "; this must be validated before the call to getTimestamps");
    return makeTimestamps(start, end, step);
}

Int64 maxSilenceInterval(const EvalSettings & settings)
{
    Int64 d = settings.min_staleness_interval;
    if (d <= 0)
        d = 5 * 60 * 1000;
    return d;
}

std::vector<LabelFilter> getCommonLabelFilters(const TimeseriesList & tss, Int64 max_binary_op_pushdown_label_values)
{
    if (tss.empty())
        return {};
    struct ValuesCounter
    {
        std::unordered_set<String> values;
        size_t count = 0;
    };
    std::unordered_map<String, ValuesCounter> m;
    for (const auto & ts : tss)
    {
        for (const auto & tag : ts->metric_name.tags)
        {
            auto it = m.find(tag.key);
            if (it == m.end())
            {
                m[tag.key] = ValuesCounter{{tag.value}, 1};
                continue;
            }
            auto & vc = it->second;
            if (static_cast<Int64>(vc.values.size()) > max_binary_op_pushdown_label_values)
            {
                /// Too many unique values found for the given tag. Do not make a filter on such values,
                /// since it may slow down search for matching time series.
                continue;
            }
            ++vc.count;
            vc.values.insert(tag.value);
        }
    }
    std::vector<LabelFilter> lfs;
    lfs.reserve(m.size());
    for (const auto & [k, vc] : m)
    {
        if (vc.count != tss.size())
        {
            /// Skip the tag, since it doesn't belong to all the time series.
            continue;
        }
        std::vector<String> values(vc.values.begin(), vc.values.end());
        LabelFilter lf;
        lf.label = k;
        if (values.size() == 1)
        {
            lf.value = values[0];
        }
        else
        {
            GoCompat::sortOrdered(values.begin(), values.end());
            lf.value = joinRegexpValues(values);
            lf.is_regexp = true;
        }
        lfs.push_back(std::move(lf));
    }
    /// Labels are unique, so any sort gives Go's order.
    std::sort(lfs.begin(), lfs.end(), [](const LabelFilter & a, const LabelFilter & b) { return a.label < b.label; });
    return lfs;
}

TimeseriesList evalExpr(const EvalConfig & ec, const ExprPtr & e)
{
    return evalExprInternal(ec, e);
}

TimeseriesList evalNumber(const EvalConfig & ec, Float64 n)
{
    auto ts = std::make_shared<Timeseries>();
    ts->timestamps = ec.getSharedTimestamps();
    ts->values.assign(ts->timestamps->size(), n);
    return {ts};
}

TimeseriesList evalString(const EvalConfig & ec, std::string_view s)
{
    auto rv = evalNumber(ec, nan);
    rv[0]->metric_name.metric_group = String{s};
    return rv;
}

TimeseriesList evalTime(const EvalConfig & ec)
{
    auto rv = evalNumber(ec, nan);
    const auto & timestamps = rv[0]->getTimestamps();
    auto & values = rv[0]->values;
    for (size_t i = 0; i < timestamps.size(); ++i)
        values[i] = static_cast<Float64>(timestamps[i]) / 1e3;
    return rv;
}

}

}
