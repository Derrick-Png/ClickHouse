/// Ported from VictoriaMetrics `app/vmselect/prometheus/prometheus.go` (`QueryHandler`, `queryRangeHandler`) (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Storages/TimeSeries/MetricsQL/QueryRunner.h>

#include <Core/Settings.h>
#include <Common/DateLUT.h>
#include <Interpreters/Context.h>
#include <Interpreters/ProcessList.h>
#include <Storages/TimeSeries/MetricsQL/Common.h>
#include <Storages/TimeSeries/MetricsQL/SeriesFetcher.h>

#include <cmath>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int TIMEOUT_EXCEEDED;
}

namespace Setting
{
    extern const SettingsMilliseconds metricsql_dedup_min_scrape_interval_ms;
    extern const SettingsMilliseconds metricsql_min_staleness_interval_ms;
    extern const SettingsMilliseconds metricsql_max_lookback_ms;
    extern const SettingsBool metricsql_set_lookback_to_step;
    extern const SettingsMilliseconds metricsql_latency_offset_ms;
    extern const SettingsMilliseconds metricsql_max_step_for_points_adjustment_ms;
    extern const SettingsBool metricsql_align_start_end;
    extern const SettingsBool metricsql_no_stale_markers;
    extern const SettingsBool metricsql_treat_dots_as_is_in_regexps;
    extern const SettingsBool metricsql_disable_implicit_conversion;
    extern const SettingsBool metricsql_exp_with_fma;
    extern const SettingsUInt64 metricsql_max_points_per_series;
    extern const SettingsUInt64 metricsql_max_points_subquery_per_series;
    extern const SettingsUInt64 metricsql_max_unique_timeseries;
    extern const SettingsUInt64 metricsql_max_binary_op_pushdown_label_values;
    extern const SettingsUInt64 metricsql_max_samples_per_query;
    extern const SettingsUInt64 metricsql_max_samples_per_series;
    extern const SettingsUInt64 metricsql_max_series_per_aggr_func;
    extern const SettingsUInt64 metricsql_max_response_series;
    extern const SettingsUInt64 max_query_size;
    extern const SettingsTimezone session_timezone;
}

namespace MetricsQL
{

namespace
{

/// `-search.maxExportSeries`: the limit on the series of the raw samples of an instant `selector[window]` query.
constexpr Int64 MAX_EXPORT_SERIES = 10'000'000;

Int64 toInt64(UInt64 value)
{
    return value > static_cast<UInt64>(std::numeric_limits<Int64>::max()) ? std::numeric_limits<Int64>::max() : static_cast<Int64>(value);
}

/// `getMaxLookback`
Int64 getMaxLookback(const EvalSettings & settings, const QueryRequest & request)
{
    Int64 d = settings.max_lookback;
    if (d == 0)
        d = settings.max_staleness_interval;
    if (request.max_lookback)
        d = *request.max_lookback;
    if (settings.set_lookback_to_step)
        d = request.step.value_or(d);
    return d;
}

/// `getLatencyOffsetMilliseconds`
Int64 getLatencyOffset(const EvalSettings & settings, const QueryRequest & request)
{
    return request.latency_offset.value_or(std::max<Int64>(settings.latency_offset, 0));
}

/// `searchutil.JoinTagFilterss`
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

void checkQueryLength(const EvalSettings & settings, const String & query)
{
    if (settings.max_query_len > 0 && static_cast<Int64>(query.size()) > settings.max_query_len)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "too long query; got {} bytes; mustn't exceed `max_query_size` = {} bytes",
            query.size(), settings.max_query_len);
}

/// Makes the evaluation config shared by both query types.
EvalConfigPtr makeEvalConfig(
    const ContextPtr & context, const StorageID & time_series_table, const std::shared_ptr<const EvalSettings> & settings, const QueryRequest & request)
{
    auto ec = std::make_shared<EvalConfig>();
    ec->max_points_per_series = settings->max_points_per_series;
    ec->max_series = settings->max_unique_timeseries;
    ec->no_cache = request.no_cache;
    ec->optimize_repeated_binary_op_subexprs = request.optimize_repeated_binary_op_subexprs;
    ec->round_digits = request.round_digits;
    ec->enforced_tag_filterss = request.extra_filters;
    ec->settings = settings;
    ec->fetcher = std::make_shared<SeriesFetcher>(context, time_series_table, settings);
    ec->query_stats = std::make_shared<QueryStats>();

    /// `-search.maxQueryDuration` is mirrored by `max_execution_time`, checked by the query's process list entry, which
    /// also stops the evaluation on `KILL QUERY`. The nested queries fetching samples share the query, so they are limited too.
    if (auto process_list_element = context->getProcessListElement())
    {
        ec->check_cancelled = [process_list_element]
        {
            /// `checkTimeLimit` returns false instead of throwing with `timeout_overflow_mode = 'break'`; MetricsQL has no
            /// partial results, so that ends the query too.
            if (!process_list_element->checkTimeLimit())
                throw Exception(ErrorCodes::TIMEOUT_EXCEEDED, "Timeout exceeded: the MetricsQL query reached `max_execution_time`");
        };
    }
    return ec;
}

/// `removeEmptyValuesAndTimeseries`
void removeEmptyValuesAndTimeseries(std::vector<Result> & tss)
{
    std::vector<Result> dst;
    dst.reserve(tss.size());
    for (auto & ts : tss)
    {
        Result r;
        r.metric_name = std::move(ts.metric_name);
        for (size_t j = 0; j < ts.values.size(); ++j)
        {
            if (std::isnan(ts.values[j]))
                continue;
            r.values.push_back(ts.values[j]);
            r.timestamps.push_back(ts.timestamps[j]);
        }
        if (!r.values.empty())
            dst.push_back(std::move(r));
    }
    tss = std::move(dst);
}

/// `adjustLastPoints`: substitutes the values of the last points on the time range (start..end] with the previous point values.
void adjustLastPoints(std::vector<Result> & tss, Int64 start, Int64 end)
{
    for (auto & ts : tss)
    {
        auto & values = ts.values;
        const auto & timestamps = ts.timestamps;
        Int64 j = static_cast<Int64>(timestamps.size()) - 1;
        if (j >= 0 && timestamps[j] > end)
        {
            /// `offset` shifts the time range beyond `end`: leave the series as is.
            continue;
        }
        while (j >= 0 && timestamps[j] > start)
            --j;
        ++j;
        Float64 last_value = nan;
        if (j > 0)
            last_value = values[j - 1];
        while (j < static_cast<Int64>(timestamps.size()) && timestamps[j] <= end)
        {
            values[j] = last_value;
            ++j;
        }
    }
}

QueryResponse runRangeQueryImpl(
    const ContextPtr & context,
    const StorageID & time_series_table,
    const std::shared_ptr<const EvalSettings> & settings,
    const QueryRequest & request,
    const String & query,
    Int64 start,
    Int64 end,
    Int64 step)
{
    Int64 lookback_delta = getMaxLookback(*settings, request);

    checkQueryLength(*settings, query);
    if (start > end)
        end = start + DEFAULT_STEP;
    /// `promql.ValidateMaxPointsPerSeries`, with the suffix `queryRangeHandler` adds to its error.
    if (step == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "step can't be equal to zero; (see -search.maxPointsPerTimeseries command-line flag)");
    if (Int64 points = (end - start) / step + 1; points > settings->max_points_per_series)
        throw Exception(ErrorCodes::BAD_ARGUMENTS,
            "too many points for the given start={}, end={} and step={}: {}; the maximum number of points is {}; "
            "(see -search.maxPointsPerTimeseries command-line flag)",
            start, end, step, points, settings->max_points_per_series);
    if (!request.no_cache)
        std::tie(start, end) = adjustStartEnd(start, end, step, *settings);

    auto ec = makeEvalConfig(context, time_series_table, settings, request);
    ec->start = start;
    ec->end = end;
    ec->step = step;
    ec->lookback_delta = lookback_delta;

    QueryResponse response;
    response.type = QueryResponse::Type::Matrix;
    response.series = exec(ec, query, false);
    response.series_fetched = ec->query_stats->series_fetched;

    if (step < settings->max_step_for_points_adjustment)
    {
        Int64 query_offset = getLatencyOffset(*settings, request);
        if (request.now - query_offset < end)
            adjustLastPoints(response.series, request.now - query_offset, request.now + step);
    }

    removeEmptyValuesAndTimeseries(response.series);
    return response;
}

}


std::shared_ptr<const EvalSettings> makeEvalSettings(const Settings & settings)
{
    auto res = std::make_shared<EvalSettings>();
    res->min_staleness_interval = static_cast<Int64>(settings[Setting::metricsql_min_staleness_interval_ms].totalMilliseconds());
    res->max_lookback = static_cast<Int64>(settings[Setting::metricsql_max_lookback_ms].totalMilliseconds());
    res->set_lookback_to_step = settings[Setting::metricsql_set_lookback_to_step];
    res->latency_offset = static_cast<Int64>(settings[Setting::metricsql_latency_offset_ms].totalMilliseconds());
    res->max_step_for_points_adjustment = static_cast<Int64>(settings[Setting::metricsql_max_step_for_points_adjustment_ms].totalMilliseconds());
    res->disable_cache = !settings[Setting::metricsql_align_start_end];
    res->no_stale_markers = settings[Setting::metricsql_no_stale_markers];
    res->treat_dots_as_is_in_regexps = settings[Setting::metricsql_treat_dots_as_is_in_regexps];
    res->disable_implicit_conversion = settings[Setting::metricsql_disable_implicit_conversion];
    res->max_points_per_series = toInt64(settings[Setting::metricsql_max_points_per_series]);
    res->max_points_subquery_per_series = toInt64(settings[Setting::metricsql_max_points_subquery_per_series]);
    res->max_unique_timeseries = toInt64(settings[Setting::metricsql_max_unique_timeseries]);
    res->max_binary_op_pushdown_label_values = toInt64(settings[Setting::metricsql_max_binary_op_pushdown_label_values]);
    res->max_samples_per_query = toInt64(settings[Setting::metricsql_max_samples_per_query]);
    res->max_samples_per_series = toInt64(settings[Setting::metricsql_max_samples_per_series]);
    res->max_series_per_aggr_func = toInt64(settings[Setting::metricsql_max_series_per_aggr_func]);
    res->max_response_series = toInt64(settings[Setting::metricsql_max_response_series]);
    /// `-search.maxQueryLen` is the length limit ClickHouse already has.
    res->max_query_len = toInt64(settings[Setting::max_query_size]);
    res->dedup_min_scrape_interval = static_cast<Int64>(settings[Setting::metricsql_dedup_min_scrape_interval_ms].totalMilliseconds());
    res->exp_with_fma = settings[Setting::metricsql_exp_with_fma];
    /// `vmselect` uses the local time zone of its host; ClickHouse's equivalent is the session time zone, which defaults
    /// to the server's.
    const String & session_timezone = settings[Setting::session_timezone].value;
    res->timezone = session_timezone.empty() ? DateLUT::serverTimezoneInstance().getTimeZone() : session_timezone;
    return res;
}


QueryResponse::Type getInstantQueryType(const Expr & expr)
{
    if (const auto * re = expr.as<RollupExpr>(); re && re->window)
    {
        /// `IsMetricSelectorWithRollup`: the raw samples of the selector, as `/api/v1/export` returns them; otherwise `IsRollup`.
        const auto * me = re->expr->as<MetricExpr>();
        return me && !re->step && !me->label_filterss.empty() ? QueryResponse::Type::Export : QueryResponse::Type::Matrix;
    }
    return QueryResponse::Type::Vector;
}

QueryResponse::Type getInstantQueryType(const ContextPtr & context, const String & query)
{
    auto settings = makeEvalSettings(context->getSettingsRef());
    return getInstantQueryType(*parseQuery(query, *settings));
}

QueryResponse runInstantQuery(const ContextPtr & context, const StorageID & time_series_table, const QueryRequest & request)
{
    auto settings = makeEvalSettings(context->getSettingsRef());

    Int64 start = request.time;
    Int64 lookback_delta = getMaxLookback(*settings, request);
    Int64 step = request.step.value_or(lookback_delta);
    if (step <= 0)
        step = DEFAULT_STEP;

    checkQueryLength(*settings, request.query);

    ExprPtr expr = parseQuery(request.query, *settings);
    if (const auto * re = expr->as<RollupExpr>(); re && re->window)
    {
        if (getInstantQueryType(*expr) == QueryResponse::Type::Export)
        {
            const auto * me = re->expr->as<MetricExpr>();
            /// `IsMetricSelectorWithRollup`: the raw samples of the selector on the window, as `/api/v1/export` returns them.
            Int64 window = re->window->nonNegativeDuration(step);
            Int64 offset = re->offset ? re->offset->duration(step) : 0;
            start -= offset;
            Int64 end = start;
            start = end - window;
            /// Do not include the data point with a timestamp matching the lower boundary of the window, as Prometheus does.
            ++start;
            if (end < start)
                end = start;

            SeriesFetcher fetcher(context, time_series_table, settings);
            SearchQuery search_query;
            search_query.label_filterss = joinTagFilterss(me->label_filterss, request.extra_filters);
            search_query.min_timestamp = start;
            search_query.max_timestamp = end;
            search_query.max_series = MAX_EXPORT_SERIES;

            QueryResponse response;
            response.type = QueryResponse::Type::Export;
            for (auto & series : fetcher.fetch(search_query))
                response.series.push_back(Result{std::move(series.metric_name), std::move(series.values), std::move(series.timestamps)});
            return response;
        }

        /// `IsRollup`: `expr[window:step]` runs as a range query of `expr` over the window.
        if (re->step)
        {
            Int64 new_step = re->step->nonNegativeDuration(step);
            if (new_step > 0)
                step = new_step;
        }
        Int64 window = re->window->nonNegativeDuration(step);
        Int64 offset = re->offset ? re->offset->duration(step) : 0;
        start -= offset;
        Int64 end = start;
        start = end - window;
        String child_query;
        re->expr->appendString(child_query);
        return runRangeQueryImpl(context, time_series_table, settings, request, child_query, start, end, step);
    }

    Int64 query_offset = getLatencyOffset(*settings, request);
    Int64 ct = request.now;
    if (!request.no_cache && ct - start < query_offset && start - ct < query_offset)
    {
        /// Adjust the start time only if `nocache` isn't set.
        Int64 start_prev = start;
        start = ct - query_offset;
        query_offset = start_prev - start;
    }
    else
    {
        query_offset = 0;
    }

    auto ec = makeEvalConfig(context, time_series_table, settings, request);
    ec->start = start;
    ec->end = start;
    ec->step = step;
    ec->lookback_delta = lookback_delta;

    QueryResponse response;
    response.type = QueryResponse::Type::Vector;
    response.series = exec(ec, request.query, true);
    response.series_fetched = ec->query_stats->series_fetched;
    if (query_offset > 0)
    {
        for (auto & series : response.series)
            for (auto & timestamp : series.timestamps)
                timestamp += query_offset;
    }
    return response;
}


QueryResponse runRangeQuery(const ContextPtr & context, const StorageID & time_series_table, const QueryRequest & request)
{
    auto settings = makeEvalSettings(context->getSettingsRef());
    return runRangeQueryImpl(context, time_series_table, settings, request, request.query, request.start, request.end, request.step.value_or(DEFAULT_STEP));
}

}

}
